// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * raid5.c : Multiple Devices driver for Linux
 *	   Copyright (C) 1996, 1997 Ingo Molnar, Miguel de Icaza, Gadi Oxman
 *	   Copyright (C) 1999, 2000 Ingo Molnar
 *	   Copyright (C) 2002, 2003 H. Peter Anvin
 *
 * RAID-4/5/6 management functions.
 * Thanks to Penguin Computing for making the RAID-6 development possible
 * by donating a test server!
 */

/*
 * BITMAP UNPLUGGING:
 *
 * The sequencing for updating the bitmap reliably is a little
 * subtle (and I got it wrong the first time) so it deserves some
 * explanation.
 *
 * We group bitmap updates into batches.  Each batch has a number.
 * We may write out several batches at once, but that isn't very important.
 * conf->seq_write is the number of the last batch successfully written.
 * conf->seq_flush is the number of the last batch that was closed to
 *    new additions.
 * When we discover that we will need to write to any block in a stripe
 * (in add_stripe_bio) we update the in-memory bitmap and record in sh->bm_seq
 * the number of the batch it will be in. This is seq_flush+1.
 * When we are ready to do a write, if that batch hasn't been written yet,
 *   we plug the array and queue the stripe for later.
 * When an unplug happens, we increment bm_flush, thus closing the current
 *   batch.
 * When we notice that bm_flush > bm_write, we write out all pending updates
 * to the bitmap, and advance bm_write to where bm_flush was.
 * This may occasionally write a bit out twice, but is sure never to
 * miss any bits.
 */

#include <linux/blkdev.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/raid/pq.h>
#include <linux/raid/xor.h>
#include <linux/async_tx.h>
#include <linux/module.h>
#include <linux/async.h>
#include <linux/seq_file.h>
#include <linux/part_stat.h>
#include <linux/cpu.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/crc32c.h>
#include <crypto/hash.h>
#include <linux/xarray.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/ratelimit.h>
#include <linux/nodemask.h>
#include <linux/build_bug.h>
#include <linux/raid/md_p.h>

#include <trace/events/block.h>
#include <linux/list_sort.h>

#include "md.h"
#include "raid_km.h"
#include "raid_km_dcl.h"
#include "raid_km_rowmap.h"
#include "raid_km_snap.h"
#include "raid_km_lost.h"
#include "raid0.h"
#include "md-bitmap.h"
#include "raid_km-log.h"
#include "../isa-l/isa-l_ec.h"

#ifdef RAIDKM_MD_FLAG_BITS
/*
 * md core with fail_last_dev / serialize_policy as mddev->flags bits
 * (RHEL 10.3): stock raid5 clears them as well.
 */
#define UNSUPPORTED_MDDEV_FLAGS			\
	((1L << MD_FAILFAST_SUPPORTED) |	\
	 (1L << MD_FAILLAST_DEV) |		\
	 (1L << MD_SERIALIZE_POLICY))
#else
#define UNSUPPORTED_MDDEV_FLAGS	(1L << MD_FAILFAST_SUPPORTED)
#endif

/*
 * RHEL 10 ABI guard.  raidkm.ko is an out-of-tree module but binds to the
 * *builtin* md_mod, so the layout of struct mddev / struct md_rdev in our md.h
 * must stay byte-identical to the running 6.12.0-211 (10.2) or 6.12.0-264
 * (10.3, same layout: kABI) kernel's.  These
 * compile-time checks lock the fork's md.h to the offsets verified against
 * vmlinux BTF during the RHEL 10.2 port; an accidental md.h edit that drifts
 * the layout fails the build here instead of corrupting memory at runtime.
 *
 * NOTE: this only catches drift in *our* md.h — the compiler sees only the
 * fork's definition, not the running kernel's.  To catch the kernel changing
 * out from under us (e.g. a future 10.2 errata kernel reordering struct mddev),
 * verify these offsets against the target vmlinux's BTF at build time
 * (e.g. `pahole -C mddev`).  Never called; __maybe_unused silences the warning.
 */
static void __maybe_unused raidkm_mddev_abi_checks(void)
{
#ifdef CONFIG_PROVE_LOCKING
	/* lockdep grows every embedded lock (mutex/spinlock/rwsem carry a
	 * lockdep_map), so the PRODUCTION offsets pinned below cannot match an
	 * instrumented debug kernel — and do not need to: the module compiles
	 * from the same headers and config as that kernel, so its layout moves
	 * identically and the binding stays correct by construction.  Skip the
	 * pins; check-mddev-abi.sh skips for the same reason. */
#elif defined(RAIDKM_TARGET_RHEL98)
	/* RHEL 9.8 builtin md core (5.14.0-687.x.el9_8): dm_gendisk after
	 * gendisk moves everything later by 8, as RHEL 10.2; recovery_cp is
	 * resync_offset (compat-rhel98.h).  Verified via pahole on the
	 * running 5.14.0-687.61.1.el9_8 BTF (2026-10-31). */
	BUILD_BUG_ON(sizeof(struct mddev)			!= 2192);
	BUILD_BUG_ON(offsetof(struct mddev, gendisk)		!= 120);
	BUILD_BUG_ON(offsetof(struct mddev, dm_gendisk)		!= 128);
	BUILD_BUG_ON(offsetof(struct mddev, level)		!= 264);
	BUILD_BUG_ON(offsetof(struct mddev, reshape_position)	!= 352);
	BUILD_BUG_ON(offsetof(struct mddev, sync_io_depth)	!= 488);
	BUILD_BUG_ON(offsetof(struct mddev, normal_io_events)	!= 600);
	BUILD_BUG_ON(offsetof(struct mddev, recovery_active)	!= 608);
	BUILD_BUG_ON(offsetof(struct mddev, resync_offset)	!= 640);
	BUILD_BUG_ON(offsetof(struct mddev, cluster_ops)	!= 2152);
	BUILD_BUG_ON(offsetof(struct md_rdev, meta_bdev)	!= 40);
#elif defined(RAIDKM_TARGET_RHEL9)
	/* RHEL 9.7 builtin md core (5.14.0-611.x.el9_7 — 6.12-era md
	 * backport).  Offsets match the mainline 6.12 layout for everything
	 * raidkm touches; RHEL tail reserves + cluster_ops grow the size.
	 * Verified via pahole on the running el9_7 BTF (2026-07-26). */
	BUILD_BUG_ON(sizeof(struct mddev)			!= 2744);
	BUILD_BUG_ON(offsetof(struct mddev, gendisk)		!= 120);
	BUILD_BUG_ON(offsetof(struct mddev, level)		!= 256);
	BUILD_BUG_ON(offsetof(struct mddev, reshape_position)	!= 344);
	BUILD_BUG_ON(offsetof(struct mddev, recovery_active)	!= 584);
	BUILD_BUG_ON(offsetof(struct mddev, cluster_ops)	!= 2704);
#elif defined(RAIDKM_TARGET_RHEL10)
	/* RHEL 10.2 / 10.3 builtin md core (6.12.0-211.x.el10_2, 6.12.0-264.x.el10_3:
	 * 10.3 keeps the layout, checked against the 264.16.1 vmlinux BTF). */
	BUILD_BUG_ON(sizeof(struct mddev)			!= 2080);
	BUILD_BUG_ON(offsetof(struct mddev, gendisk)		!= 120);
	BUILD_BUG_ON(offsetof(struct mddev, dm_gendisk)		!= 128);
	BUILD_BUG_ON(offsetof(struct mddev, level)		!= 264);
	BUILD_BUG_ON(offsetof(struct mddev, reshape_position)	!= 352);
	BUILD_BUG_ON(offsetof(struct mddev, sync_io_depth)	!= 488);
	BUILD_BUG_ON(offsetof(struct mddev, normal_io_events)	!= 600);
	BUILD_BUG_ON(offsetof(struct mddev, recovery_active)	!= 608);
	BUILD_BUG_ON(offsetof(struct mddev, cluster_ops)	!= 2040);
	BUILD_BUG_ON(offsetof(struct md_rdev, meta_bdev)	!= 40);
#elif defined(RAIDKM_TARGET_UBUNTU2604)
	/* Ubuntu 26.04 md core (kernel 7.0; md is builtin, like RHEL 10 —
	 * struct mddev in vmlinux BTF).  Stock 7.0.0-43 headers
	 * (md-ubuntu2604/); the same layout in every 7.0 flavour's BTF but
	 * realtime (md-ubuntu2604/README).  The deploy-time re-check lives in
	 * check-mddev-abi.sh. */
	BUILD_BUG_ON(sizeof(struct mddev)			!= 1936);
	BUILD_BUG_ON(offsetof(struct mddev, gendisk)		!= 120);
	BUILD_BUG_ON(offsetof(struct mddev, dm_gendisk)		!= 128);
	BUILD_BUG_ON(offsetof(struct mddev, level)		!= 264);
	BUILD_BUG_ON(offsetof(struct mddev, reshape_position)	!= 352);
	BUILD_BUG_ON(offsetof(struct mddev, sync_io_depth)	!= 488);
	BUILD_BUG_ON(offsetof(struct mddev, normal_io_events)	!= 600);
	BUILD_BUG_ON(offsetof(struct mddev, recovery_active)	!= 608);
	BUILD_BUG_ON(offsetof(struct mddev, cluster_ops)	!= 1896);
	BUILD_BUG_ON(offsetof(struct md_rdev, meta_bdev)	!= 40);
	/* builtin md core's own width (atomic_t), not the fork's atomic64_t */
	BUILD_BUG_ON(sizeof_field(struct mddev, recovery_active) != 4);
#else
	/* mainline / Debian 6.12 md core (verified via BTF on Debian 13
	 * trixie, 6.12.x-amd64). The kernel-side check (check-mddev-abi.sh,
	 * pahole vs /sys/kernel/btf) is the authoritative guard; these are
	 * a compile-time backstop against fork-side md.h drift. */
	BUILD_BUG_ON(sizeof(struct mddev)			!= 2336);
	BUILD_BUG_ON(offsetof(struct mddev, gendisk)		!= 120);
	BUILD_BUG_ON(offsetof(struct mddev, level)		!= 256);
	BUILD_BUG_ON(offsetof(struct mddev, reshape_position)	!= 344);
	BUILD_BUG_ON(offsetof(struct mddev, recovery_active)	!= 584);
#endif
}

#define cpu_to_group(cpu) cpu_to_node(cpu)
#define ANY_GROUP NUMA_NO_NODE

#define RAID5_MAX_REQ_STRIPES 256

static bool devices_handle_discard_safely = false;
module_param(devices_handle_discard_safely, bool, 0644);
MODULE_PARM_DESC(devices_handle_discard_safely,
		 "Set to Y if all devices in each array reliably return zeroes on reads from discarded regions");

static int default_group_thread_cnt = -1;
module_param(default_group_thread_cnt, int, 0644);
MODULE_PARM_DESC(default_group_thread_cnt,
		 "Initial group_thread_cnt for new arrays (-1 = auto: max(num_online_cpus()/(2*num_possible_nodes()), 2); 0 = disabled).");

/*
 * Starting stripe cache.  The cache grows on demand, but only through a narrow
 * window in raid5_get_active_stripe(): once one request is waiting for a
 * stripe (R5_INACTIVE_BLOCKED), later requests skip the allocation attempt that
 * asks raid5d to grow it.  With worker groups a fresh array under sustained
 * large I/O can stay at or near the old 256-stripe start: intermittently
 * measured at 1.6-2.1 GB/s against ~6.2 GB/s on 8+2 (1 MiB QD8 x4 on
 * null_blk).  4 jobs x QD8 of 1 MiB rows need ~1,000 stripe heads, so start
 * there, capped by a memory budget so very wide arrays keep a modest
 * footprint.
 */
#define RAIDKM_STRIPE_CACHE_START	1024
#define RAIDKM_STRIPE_CACHE_BUDGET_KB	(128 * 1024)

static int default_stripe_cache_size = -1;
module_param(default_stripe_cache_size, int, 0644);
MODULE_PARM_DESC(default_stripe_cache_size,
		 "Initial stripe_cache_size for new arrays (-1 = auto: 1024 stripes, capped at a 128 MiB cache and never below 256; 0 = the stock 256 start; N = N stripes).");

static int default_bio_sort = -1;
module_param(default_bio_sort, int, 0644);
MODULE_PARM_DESC(default_bio_sort,
		 "Collect member bios and submit them in stripe-sector order (sysfs rk_bio_sort) for new arrays: -1 = auto (writes only, on rotational members, as upstream), 0 = off, 1 = writes, 2 = resync/recovery stripes only (reads and writes).");

static int default_batch_flush = -1;
module_param(default_batch_flush, int, 0644);
MODULE_PARM_DESC(default_batch_flush,
		 "Send each stripe batch's member bios as soon as the md worker has handled the batch (sysfs rk_batch_flush) for new arrays: -1 = auto (on when every member is non-rotational), 0 = off, 1 = on.");

static bool default_batch_mparity = true;
module_param(default_batch_mparity, bool, 0644);
MODULE_PARM_DESC(default_batch_mparity,
		 "Initial rk_batch_mparity for new arrays: batch full-row writes at m > 2, so they reach the members in chunk-sized requests (default Y; N restores per-stripe writes).");

static bool default_row_rebuild = true;
module_param(default_row_rebuild, bool, 0644);
MODULE_PARM_DESC(default_row_rebuild,
		 "Initial rk_row_rebuild for new arrays: rebuild a whole chunk at a time through the row layer (default Y; N restores the 4 KiB stripe-cache rebuild).");

static bool default_row_sync;
module_param(default_row_sync, bool, 0644);
MODULE_PARM_DESC(default_row_sync,
		 "Initial rk_row_sync for new arrays: run resync, check and repair of a healthy array a whole chunk at a time through the row layer (default N = the 4 KiB stripe-cache pass).");

static int default_row_rebuild_window = -1;
module_param(default_row_rebuild_window, int, 0644);
MODULE_PARM_DESC(default_row_rebuild_window,
		 "Initial rk_row_rebuild_window for new arrays: chunks the row rebuild may run ahead of md's cursor (-1 = built-in default, 64; 0 = synchronous bands, the engine before the window).");

static bool default_dcl_row_rebuild = true;
module_param(default_dcl_row_rebuild, bool, 0644);
MODULE_PARM_DESC(default_dcl_row_rebuild,
		 "Initial rk_dcl_row_rebuild for new arrays: drive declustered population through the row engine, so the spare column is written a chunk at a time instead of in 4 KiB stripe writes (default Y; N = the stripe path).");

/*
 * delayed_list liveness.  A DELAYED stripe waits on delayed_list until
 * preread_active_stripes falls below IO_THRESHOLD, which a saturating load of
 * REQ_SYNC writes (every O_DIRECT write is one) can prevent for as long as it
 * lasts.  Two guards, each with its own switch so either can be the control
 * arm of a measurement:
 */
static bool sync_write_nodelay = true;
module_param(sync_write_nodelay, bool, 0644);
MODULE_PARM_DESC(sync_write_nodelay,
		 "A stripe with a pending REQ_SYNC write takes the preread token instead of being delayed when it lost it to an earlier write on the same stripe (default Y).");

static unsigned int delayed_max_age_ms = 100;
module_param(delayed_max_age_ms, uint, 0644);
MODULE_PARM_DESC(delayed_max_age_ms,
		 "Activate a stripe that has waited this long on delayed_list even while prereads are active (default 100; 0 = never, the stock behaviour).");

static unsigned int overlap_warn_secs = 5;
module_param(overlap_warn_secs, uint, 0644);
MODULE_PARM_DESC(overlap_warn_secs,
		 "Report a writer that has waited this long on R5_Overlap, with the state of the stripe it waits for (default 5; 0 = wait silently).");

static bool debug_row_rebuild_pages;
module_param(debug_row_rebuild_pages, bool, 0644);
MODULE_PARM_DESC(debug_row_rebuild_pages,
 "Testing: build the row rebuild buffers from order-0 pages instead of chunk-sized folios, as when no folio is available (default N).");

static bool default_row_dread = true;
module_param(default_row_dread, bool, 0644);
MODULE_PARM_DESC(default_row_dread,
		 "Initial rk_row_dread for new arrays: serve degraded reads through the row layer (default Y; N restores the 4 KiB stripe-cache path).");

/*
 * On by default: a full, aligned row written through the 4 KiB stripe cache
 * costs a stripe_head, a hash-lock round trip and (where raidkm counts the
 * bitmap) a bitmap count per 4 KiB per member, and those serialise -- an
 * NVMe array tops out near 4-6 GiB/s with most CPUs idle (a field report).  The
 * row path takes the same write as one request per member.
 */
static bool default_row_write = true;
module_param(default_row_write, bool, 0644);
MODULE_PARM_DESC(default_row_write,
		 "Initial rk_row_write for new arrays: write a full, aligned row as one request per member instead of through the 4 KiB stripe cache (default Y; N sends every write through the stripe cache).");

/*
 * Rows in flight through the row path.  A row that finds none free goes
 * through the stripe cache (write_nobuf) -- slowly, and it holds up the rows
 * around it.  1 MiB rows on NVMe members modelled at 5.5 GB/s (null_blk,
 * a field-reported setup) took 23-27% of rows to the stripe cache at 64 rows under 96-256
 * x 4 MiB writes and ~0% at 256, writing 20-30% more; light load was the
 * same either way.  Auto sizing aims at 256 MiB of row data in flight, at
 * least the old fixed 64 rows, and in any case at most 256 MiB of parity
 * buffers: each context holds m chunks of them, and the pool keeps what a
 * burst built until the knob changes or the array stops.
 */
#define RK_ROW_WRITE_BYTES	(256ULL << 20)	/* row data in flight (auto) */
#define RK_ROW_PARITY_BYTES	(256ULL << 20)	/* parity buffers held (auto) */
#define RK_ROW_WRITE_DEPTH_MIN	64
#define RK_ROW_WRITE_DEPTH_MAX	1024

static int default_row_write_depth = -1;
module_param(default_row_write_depth, int, 0644);
MODULE_PARM_DESC(default_row_write_depth,
		 "Initial rk_row_write_depth for new arrays (<= 0 = auto: 256 MiB of row data in flight, at least 64 rows, at most 256 MiB of parity buffers and 1024 rows; N = N rows, at most 1024).");

/*
 * The auto rk_row_write_depth for the current geometry: k chunks of data
 * and m of parity buffer a row.  The row path is off on declustered arrays,
 * so their k does not matter here.
 */
static int raidkm_row_write_depth_auto(struct r5conf *conf)
{
	u64 chunk = (u64)conf->chunk_sectors << 9;
	u64 k = max(conf->raid_disks - conf->m, 1);
	u64 m = max(conf->m, 1);
	u64 rows;

	if (!chunk)
		return RK_ROW_WRITE_DEPTH_MIN;
	rows = max_t(u64, div64_u64(RK_ROW_WRITE_BYTES, chunk * k),
		     RK_ROW_WRITE_DEPTH_MIN);
	rows = min(rows, div64_u64(RK_ROW_PARITY_BYTES, chunk * m));
	return clamp_t(u64, rows, 1, RK_ROW_WRITE_DEPTH_MAX);
}
unsigned int raidkm_dcl_pop_window = RKDCL_REB_WINDOW;
module_param(raidkm_dcl_pop_window, uint, 0644);
MODULE_PARM_DESC(raidkm_dcl_pop_window,
		 "Declustered population completion window in 4 KiB granules, fixed when an array is loaded (default 16384 = 64 MiB; rounded up to a power of two). A throughput knob, not a correctness bound: population waits rather than overrun it. Small values exist to drive that wait on small test devices.");

/*
 * Row layer.  A row is one chunk-sized band at the same member offset across a
 * stripe's members, identified by (member sector >> chunk bits, declustered
 * group).  Row operations read several members of a row outside the stripe
 * cache, so they are only valid if no member of the row changed meanwhile.
 *
 * Every member write the stripe cache issues is counted per row: before a
 * stripe head's first member write, its row's @inflight and @gen go up; when
 * its last member write completes, @inflight comes down.  A row reader
 * snapshots @gen while @inflight is zero, reads, and requires both unchanged
 * afterwards; otherwise the stripe cache serves the read.  Readers never block
 * writers.  Buckets are hashed, so a collision only costs a spurious retry.
 */
#define RAIDKM_ROW_BUCKET_BITS	12
#define RAIDKM_ROW_BUCKETS	(1 << RAIDKM_ROW_BUCKET_BITS)

struct raidkm_row_bucket {
	atomic_t	inflight;	/* stripe heads with member writes out */
	atomic_t	gen;		/* bumped when such a stripe starts */
};

static struct workqueue_struct *raidkm_row_wq;

static inline struct raidkm_row_bucket *
raidkm_row_bucket(struct r5conf *conf, sector_t member_sector, int group)
{
	u64 key = (member_sector >> ilog2(conf->chunk_sectors)) ^
		  ((u64)(u16)group << 48);

	return &conf->row_buckets[(key * 0x9E3779B97F4A7C15ULL) >>
				  (64 - RAIDKM_ROW_BUCKET_BITS)];
}

/*
 * Rows a full-row write owns (raidkm_row_write_prep).  One slot per hash of
 * the row, holding row + 1 while the row is being written, 0 otherwise.  A
 * slot holds exactly one row: a second row that hashes to a busy slot is not
 * locked, its write just goes to the stripe cache, and a lookup compares the
 * row itself, so a collision never makes the stripe cache wait for a row it
 * is not touching.
 *
 * raid5_get_active_stripe() consults the table under the stripe's hash lock
 * (only while row writes are in flight), and the row writer walks the row's
 * stripes under those same locks after setting its slot, so every lookup of
 * the row either happened before the walk -- the writer then finds the stripe
 * in use and gives the row up -- or sees the slot and waits.
 */
#define RAIDKM_ROW_WLOCK_BITS	16	/* 64 x RK_ROW_WRITE_DEPTH_MAX slots */
#define RAIDKM_ROW_WLOCK_SLOTS	(1 << RAIDKM_ROW_WLOCK_BITS)
/*
 * Fairness.  A stripe-cache request that waits for a row sets WANTED on the
 * slot; the unlock then leaves the slot at row + 1 | GRACE instead of 0, which
 * no longer reads as locked but refuses the next row write's cmpxchg, until
 * the waiter has its stripe and clears it (raid5_get_active_stripe).  Without
 * it, back-to-back full-row writes could take the row again every time,
 * before the woken waiter looks.
 */
#define RAIDKM_ROW_WLOCK_WANTED	(1ULL << 63)
#define RAIDKM_ROW_WLOCK_GRACE	(1ULL << 62)

static inline u64 raidkm_row_of(struct r5conf *conf, sector_t member_sector)
{
	sector_div(member_sector, conf->chunk_sectors);
	return member_sector;
}

static inline atomic64_t *raidkm_row_wslot(struct r5conf *conf, u64 row)
{
	return &conf->row_wlock[(row * 0x9E3779B97F4A7C15ULL) >>
				(64 - RAIDKM_ROW_WLOCK_BITS)];
}

/* is the row holding stripe @sector (member sector) being row-written? */
static inline bool raidkm_row_wlocked(struct r5conf *conf, sector_t sector,
				      int dcl_group)
{
	u64 row;

	if (likely(!atomic_read(&conf->row_writes)) || dcl_group ||
	    !conf->row_wlock)
		return false;
	row = raidkm_row_of(conf, sector);
	return (atomic64_read(raidkm_row_wslot(conf, row)) &
		~RAIDKM_ROW_WLOCK_WANTED) == row + 1;
}

/* a waiter is about to sleep on the row of @sector: ask for it next */
static inline void raidkm_row_wwant(struct r5conf *conf, sector_t sector)
{
	u64 row = raidkm_row_of(conf, sector);

	atomic64_cmpxchg(raidkm_row_wslot(conf, row), row + 1,
			 (row + 1) | RAIDKM_ROW_WLOCK_WANTED);
}

/* ... and it has its stripe: the row is fair game again */
static inline void raidkm_row_wgot(struct r5conf *conf, sector_t sector)
{
	u64 row = raidkm_row_of(conf, sector);

	atomic64_cmpxchg(raidkm_row_wslot(conf, row),
			 (row + 1) | RAIDKM_ROW_WLOCK_GRACE, 0);
}

/*
 * ops_run_io: count one member write bio of @sh.  The first write of an
 * ops_run_io call also takes a guard reference, dropped by
 * raidkm_row_wguard_drop() once the call has issued everything, so a bio that
 * completes before its siblings are issued cannot close the row's window early.
 * ops_run_io never runs concurrently for one stripe, so a zero count seen here
 * has no bio outstanding.
 */
static inline void raidkm_row_wget(struct r5conf *conf, struct stripe_head *sh)
{
	if (!test_and_set_bit(STRIPE_ROW_GUARD, &sh->state) &&
	    !atomic_inc_not_zero(&sh->row_wpending)) {
		struct raidkm_row_bucket *b =
			raidkm_row_bucket(conf, sh->sector, sh->dcl_group);

		atomic_set(&sh->row_wpending, 1);
		atomic_inc(&b->inflight);
		atomic_inc(&b->gen);
	}
	atomic_inc(&sh->row_wpending);
}

static inline void raidkm_row_wput(struct r5conf *conf, struct stripe_head *sh)
{
	if (atomic_dec_and_test(&sh->row_wpending))
		atomic_dec(&raidkm_row_bucket(conf, sh->sector,
					      sh->dcl_group)->inflight);
}

/* drop the guards ops_run_io took on @head_sh and its batch members */
static void raidkm_row_wguard_drop(struct r5conf *conf,
				   struct stripe_head *head_sh)
{
	struct stripe_head *sh = head_sh;

	do {
		if (test_and_clear_bit(STRIPE_ROW_GUARD, &sh->state))
			raidkm_row_wput(conf, sh);
		if (!head_sh->batch_head)
			break;
		sh = list_first_entry(&sh->batch_list, struct stripe_head,
				      batch_list);
	} while (sh != head_sh);
}
static struct workqueue_struct *raid5_wq;

static void raid5_quiesce(struct mddev *mddev, int quiesce);

/* Stripe identity is (sector, dcl_group): on a declustered array every
 * group of a row lives at the SAME device sector on its member disks
 * (dense per-row packing, design doc D3), so the group is part of the
 * hash and of every identity comparison.  dcl_group is always 0 on
 * non-declustered arrays, making all of this bit-identical to the
 * historical sector-only behaviour there (7919 is prime, * 0 == 0). */
static inline struct hlist_head *stripe_hash(struct r5conf *conf, sector_t sect,
					     int dcl_group)
{
	int hash = ((sect >> RAID5_STRIPE_SHIFT(conf)) +
		    (sector_t)dcl_group * 7919) & HASH_MASK;
	return &conf->stripe_hashtbl[hash];
}

static inline int stripe_hash_locks_hash(struct r5conf *conf, sector_t sect,
					 int dcl_group)
{
	return ((sect >> RAID5_STRIPE_SHIFT(conf)) +
		(sector_t)dcl_group * 7919) & STRIPE_HASH_LOCKS_MASK;
}

/* Declustered Phase 3/3b: the spare-column redirect
 * (notes/declustered-population-design.md §1).  While spare assignments
 * {X_i -> spare col j_i} are active, a slot mapped to an X_i is served
 * elsewhere:
 *
 *   WRITES redirect to spare_disk(row) for ALL rows the moment the
 *   assignment arms — a write to a not-yet-populated row lands on the spare
 *   AND updates parity, so the later population decode reproduces the same
 *   bytes (idempotent); anything narrower reopens the populated-but-unmarked
 *   stale-spare window.
 *   READS redirect only below the prefix mark (rows whose population write
 *   completed); above it the slot stays failed and decodes on the fly.
 *   POPULATED redirects both, unconditionally.
 *
 * MULTI-ASSIGNMENT (3b): spare columns rotate over ALL pool disks, so a
 * redirect can land on another failed-and-assigned disk (rows where j_2's
 * physical disk IS X_1).  Resolution CHAINS until it reaches a live disk or
 * dead-ends (uncovered POPULATING hop -> decode).  Bijectivity makes chains
 * vertex-disjoint and cycle-free from group columns (dcl_resolve in
 * raid_km_dcl.h is the reference; simulator P4 proves the invariants).
 * Only ONE entry is ever POPULATING, so the prefix mark is global.
 *
 * reb_mark is kept in DEVICE SECTORS (a row is covered iff its whole chunk
 * is below the mark).  State transitions that would move a mapping backwards
 * (retiring assignments for rebalance) happen only under a full quiesce.
 */
static inline int raidkm_dcl_redirect(struct r5conf *conf, int disk,
				      sector_t row, bool for_write)
{
	/* Pairs with the smp_store_release(&conf->nreb, ...) in
	 * raidkm_dcl_arm: entries below the acquired count are fully
	 * published.  (Retire shrinks nreb under a full quiesce, so no
	 * reader is in flight for that direction.) */
	int nreb = smp_load_acquire(&conf->nreb);
	int hops;

	if (likely(!nreb))
		return disk;
	for (hops = 0; hops <= nreb; hops++) {
		bool to_spare;
		int i;

		for (i = 0; i < nreb; i++)
			if (conf->reb[i].disk == disk)
				break;
		if (i == nreb)
			return disk;		/* live endpoint */
		/* "covered" == this row's whole chunk is below the mark.
		 * Only the transient states pay the atomic mark read — the
		 * long-lived POPULATED steady state must stay two loads. */
		switch (conf->reb[i].state) {
		case RKDCL_ASSIGN_POPULATED:
			to_spare = true;	/* always served from spare */
			break;
		case RKDCL_ASSIGN_POPULATING:
			/* writes redirect for ALL rows (§1); reads below the
			 * mark are on the spare, above it decode on the fly */
			to_spare = for_write ||
				(row + 1) * conf->chunk_sectors <=
					(u64)atomic64_read(&conf->reb_mark);
			break;
		case RKDCL_ASSIGN_COPYING:
			/* Phase 4 offset-split: below the mark the content is
			 * on R (the replacement == this slot's natural disk,
			 * so DON'T redirect); at/above it still on the spare */
			to_spare = (row + 1) * conf->chunk_sectors >
					(u64)atomic64_read(&conf->reb_mark);
			break;
		default:
			to_spare = false;	/* NONE: no redirect */
		}
		if (!to_spare)
			return disk;		/* R (below mark) / decode */
		disk = dcl_disk(conf->dcl, row,
				conf->dcl->ngroups * conf->dcl->g +
				conf->reb[i].spare);
	}
	return disk;	/* spare-only cycle; group slots never get here */
}

/* A capacity-shrinking dcl reshape (pool shrink N->N-g, spare-count
 * increase) walks BACKWARD: its frontier DESCENDS from the top row and the
 * un-migrated (old-geometry) region sits BELOW it — the mirror of the
 * forward kinds.  Direction is a pure function of the two maps (the new
 * geometry packing fewer data cells per row == backward), so the selectors
 * need no extra published state. */
static inline bool raidkm_dcl_backward(const struct dcl_geom *oge,
				       const struct dcl_geom *nge)
{
	return (u32)nge->ngroups * nge->k < (u32)oge->ngroups * oge->k;
}

/* Declustered reshape: pick the geometry that applies to a given physical
 * device chunk row.  Forward (pool expansion, add-parity/add-data,
 * spare-count decrease): a row < reshape_frontier_row has been migrated to
 * the NEW geometry (conf->dcl); a row at/above it still holds OLD-geometry
 * content (conf->prev_dcl).  Backward (capacity-shrinking): the comparison
 * mirrors — rows below the descending frontier are still OLD.  When no
 * reshape is running prev_dcl == NULL and this always returns conf->dcl —
 * the steady-state path is bit-identical.
 * See notes/declustered-reshape-design.md §3.2 and dcl-shrink-design.md. */
static inline struct dcl_geom *raidkm_dcl_geom_for_row(struct r5conf *conf,
						       sector_t row)
{
	/* Single load: prev_dcl is unpublished lock-free at finalize, and a
	 * check-then-reload could return NULL (or worse) to a caller that
	 * passed the check.  Same in every prev_dcl selector below. */
	struct dcl_geom *prev = READ_ONCE(conf->prev_dcl);

	if (prev) {
		if (raidkm_dcl_backward(prev, conf->dcl)) {
			/* The frontier RESTS at 0 between reshapes, which for
			 * the flipped comparison means all-migrated — so a
			 * backward start must publish the armed frontier
			 * BEFORE prev_dcl (smp_wmb() there); pair it here so
			 * seeing prev non-NULL implies seeing the armed
			 * frontier, never the resting 0. */
			smp_rmb();
			if (row < READ_ONCE(conf->reshape_frontier_row))
				return prev;
		} else if (row >= READ_ONCE(conf->reshape_frontier_row)) {
			return prev;
		}
	}
	return conf->dcl;
}

/* Same selection keyed by a LOGICAL chunk instead of a device row: a chunk is
 * migrated iff its NEW-geometry row is on the migrated side of the frontier.
 * Forward: the new map packs data denser into lower rows (new_row(c) <=
 * old_row(c)), so migrated == nrow < frontier.  Backward (shrink): the new
 * map packs SPARSER (new_row(c) >= old_row(c)) and the frontier descends, so
 * migrated == nrow >= frontier.  Either way this is consistent with
 * raidkm_dcl_geom_for_row on the row the chunk lands at. */
static inline struct dcl_geom *raidkm_dcl_geom_for_chunk(struct r5conf *conf,
							 sector_t logical_chunk)
{
	struct dcl_geom *ge = conf->dcl;
	struct dcl_geom *prev = READ_ONCE(conf->prev_dcl);

	if (prev) {
		sector_t nrow = logical_chunk;

		sector_div(nrow, ge->ngroups * ge->k);	/* NEW-geometry row */
		if (raidkm_dcl_backward(prev, ge)) {
			smp_rmb();	/* pairs with the backward start's
					 * frontier-before-prev publish; see
					 * raidkm_dcl_geom_for_row */
			if (nrow < READ_ONCE(conf->reshape_frontier_row))
				return prev;
		} else if (nrow >= READ_ONCE(conf->reshape_frontier_row)) {
			return prev;
		}
	}
	return ge;
}

/* Geometry of an ACTIVE STRIPE.  During a g-CHANGING reshape (add-parity /
 * add-data) the stripe carries its geometry in sh->disks (built at
 * prev_dcl->g by init_stripe for the un-migrated region, dcl->g below the
 * frontier) — key on THAT, never on the moving frontier, so every accessor
 * of one stripe resolves the same geometry no matter when it runs
 * (raidkm_sh_dcl_prev, raid_km.h).  g-PRESERVING reshapes (pool expansion,
 * spare-count) can't discriminate by width but don't need to for the EC
 * dimensions; their placement stays row-keyed exactly as shipped (the band
 * claim + quiesce pulse brackets frontier movement).  Steady state
 * (prev_dcl NULL) collapses to conf->dcl. */
static inline struct dcl_geom *raidkm_sh_dcl_geom(struct r5conf *conf,
						  struct stripe_head *sh,
						  sector_t row)
{
	struct dcl_geom *prev = READ_ONCE(conf->prev_dcl);

	if (prev && prev->g != conf->dcl->g)
		return sh->disks == (int)prev->g ? prev : conf->dcl;
	return raidkm_dcl_geom_for_row(conf, row);
}

/* Declustered D1: slot -> physical disk.  A pure function of
 * (sh->sector, dcl_group, slot) — row == device chunk, logical column ==
 * group*g + slot — so no per-stripe ddisk[] storage is needed at all.
 * Identity on non-declustered arrays.  The _w variant is the WRITE-side
 * map (see raidkm_dcl_redirect); every other consumer wants the read map. */
static inline int raidkm_sh_pdisk_rw(struct r5conf *conf,
				     struct stripe_head *sh, int i,
				     bool for_write)
{
	struct dcl_geom *ge;
	sector_t row;
	int disk;

	if (!conf->dcl)
		return i;
	row = sh->sector;
	sector_div(row, conf->chunk_sectors);
	ge = raidkm_sh_dcl_geom(conf, sh, row);
	disk = dcl_disk(ge, row, sh->dcl_group * ge->g + i);
	return raidkm_dcl_redirect(conf, disk, row, for_write);
}

static inline int raidkm_sh_pdisk(struct r5conf *conf,
				  struct stripe_head *sh, int i)
{
	return raidkm_sh_pdisk_rw(conf, sh, i, false);
}

static inline int raidkm_sh_pdisk_w(struct r5conf *conf,
				    struct stripe_head *sh, int i)
{
	return raidkm_sh_pdisk_rw(conf, sh, i, true);
}

/* The GROUP COLUMN whose write-chain traverses disk X in this row, or -1
 * when none does (X holds an unassigned spare column, or a content-free
 * spare-only cycle/self-loop).  Found by the INVERSE walk: X's column; if
 * it is the spare of an active assignment, step to that assignment's disk
 * (its unique predecessor) and repeat.  At most one chain traverses any
 * disk per row (vertex-disjointness), so this is THE candidate — the
 * population pass rebuilds exactly this slot and the write-side chain
 * re-materialises every hop's content at the live endpoint.  This replaces
 * the single-assignment "X at a spare column -> skip" rule: rows where X
 * held ANOTHER assignment's live spare content walk back to that
 * assignment's root. */
static inline int raidkm_dcl_chain_root(struct r5conf *conf, sector_t row,
					int X)
{
	int nreb = smp_load_acquire(&conf->nreb);	/* pairs with arm */
	int hops;

	for (hops = 0; hops <= nreb; hops++) {
		u32 lcol = dcl_lcol(conf->dcl, row, X);
		int i, j;

		if (lcol < conf->dcl->ngroups * conf->dcl->g)
			return (int)lcol;	/* group column: root found */
		j = (int)(lcol - conf->dcl->ngroups * conf->dcl->g);
		for (i = 0; i < nreb; i++)
			if (conf->reb[i].spare == j)
				break;
		if (i == nreb)
			return -1;	/* unassigned spare: content-free */
		X = conf->reb[i].disk;	/* unique predecessor */
	}
	return -1;		/* spare-only cycle: content-free */
}

/* The population target slot of THIS stripe, or -1: the slot whose
 * write-chain traverses the POPULATING X (at most one per row) when its
 * group is the one the population pass issued for this row. */
static inline int raidkm_dcl_pop_slot(struct r5conf *conf,
				      struct stripe_head *sh)
{
	/* Single load: the completion path stores reb_pop = -1 from the
	 * sync thread while straggler sync stripes are still handled on
	 * raid5d — a re-load between guard and index would read reb[-1]. */
	int pop = READ_ONCE(conf->reb_pop);
	sector_t row;
	int root;

	if (pop < 0 || pop >= conf->nreb)
		return -1;
	/* POPULATING only: reb_pop also indexes a COPYING entry for whole
	 * copy sessions, and a stripe that runs through here then (a REQUESTED
	 * check/repair, dirty-assemble resync stripes) must NOT be treated as
	 * a population target — it would advance the COPY's mark without
	 * writing R and skip the parity verify on X's chain rows. */
	if (READ_ONCE(conf->reb[pop].state) != RKDCL_ASSIGN_POPULATING)
		return -1;
	row = sh->sector;
	sector_div(row, conf->chunk_sectors);
	root = raidkm_dcl_chain_root(conf, row, conf->reb[pop].disk);
	if (root < 0)
		return -1;			/* content-free row */
	if (root / (int)conf->dcl->g != sh->dcl_group)
		return -1;			/* other group's stripe */
	return root % (int)conf->dcl->g;
}

/* Is @X still the disk a population is running for?  Single load of reb_pop,
 * as in raidkm_dcl_pop_slot(): a retire stores -1 under a running pass. */
static inline bool raidkm_dcl_populating(struct r5conf *conf, int X)
{
	int pop = READ_ONCE(conf->reb_pop);

	return pop >= 0 && pop < READ_ONCE(conf->nreb) &&
	       READ_ONCE(conf->reb[pop].state) == RKDCL_ASSIGN_POPULATING &&
	       READ_ONCE(conf->reb[pop].disk) == X;
}

/* dcl_selftest cross-check hooks (raid_km-dcl.c): evaluate the RUNTIME
 * chain walks on a synthetic conf so the selftest can assert them
 * equivalent to the KERNEL-CORE reference (dcl_resolve / dcl_chain_root /
 * dcl_chain_traverses) over full periods — the walks themselves are static
 * inline and operate on conf->reb[], so this is the only way the selftest
 * can reach the exact code the I/O path executes. */
int raidkm_dcl_test_redirect(struct r5conf *conf, int disk, sector_t row,
			     bool for_write)
{
	return raidkm_dcl_redirect(conf, disk, row, for_write);
}

int raidkm_dcl_test_chain_root(struct r5conf *conf, sector_t row, int X)
{
	return raidkm_dcl_chain_root(conf, row, X);
}

/* P0 reshape-plumbing cross-check (dcl_reshape_selftest, raid_km-dcl.c): with
 * a synthetic conf carrying prev_dcl (OLD map), dcl (NEW map) and a frozen
 * reshape_frontier_row, sweep the OLD logical address space and assert the two
 * geometry selectors agree with each other and with the frontier rule:
 *   - geom_for_chunk(c) picks the NEW map iff c's NEW-geometry row < frontier;
 *   - the device row that map lands c on then selects the SAME geometry via
 *     geom_for_row — so the forward map and every slot->disk / inverse lookup
 *     on the resulting stripe run under one consistent geometry.
 * Returns 0 on success; -1 (frontier rule) or -2 (chunk/row disagreement) with
 * *bad = the first offending logical chunk. */
int raidkm_dcl_test_reshape(struct r5conf *conf, u64 old_rows, u64 *bad)
{
	struct dcl_geom *newge = conf->dcl;
	u32 nspan = newge->ngroups * newge->k;
	u64 old_chunks = old_rows * (u64)conf->prev_dcl->ngroups *
			 conf->prev_dcl->k;
	u64 c;

	for (c = 0; c < old_chunks; c++) {
		struct dcl_geom *gc = raidkm_dcl_geom_for_chunk(conf, c);
		struct dcl_addr a;
		u64 nrow = c;
		bool migrated;

		sector_div(nrow, nspan);
		/* the frontier rule mirrors for a backward (capacity-shrinking)
		 * transition: the migrated region is AT/ABOVE the descending
		 * frontier (see raidkm_dcl_geom_for_chunk) */
		migrated = raidkm_dcl_backward(conf->prev_dcl, newge) ?
			nrow >= conf->reshape_frontier_row :
			nrow < conf->reshape_frontier_row;
		if ((gc == newge) != migrated) {
			*bad = c;
			return -1;
		}
		dcl_forward(gc, c, &a);
		if (raidkm_dcl_geom_for_row(conf, a.row) != gc) {
			*bad = c;
			return -2;
		}
	}
	return 0;
}

/* Declustered: which group of its row a LOGICAL sector belongs to (the
 * (sector, group) stripe-identity discriminator).  0 when not declustered.
 * `previous` selects the OLD map of a live reshape explicitly (the stripe
 * path's choice, from get_reshape_loc) so the group is derived under the
 * SAME geometry as the stripe's sector/pd_idx/width — never re-keyed off
 * the moving frontier; previous==0 callers stay frontier-keyed. */
static inline int raidkm_dcl_group_of(struct r5conf *conf, sector_t logical,
				      int previous)
{
	struct dcl_geom *ge;
	sector_t chunk;
	u32 dcol;

	if (!conf->dcl)
		return 0;
	chunk = logical;
	sector_div(chunk, conf->chunk_sectors);
	if (previous)
		ge = READ_ONCE(conf->prev_dcl);
	else
		ge = NULL;
	if (!ge)
		ge = raidkm_dcl_geom_for_chunk(conf, chunk);
	dcol = sector_div(chunk, ge->ngroups * ge->k);
	return dcol / ge->k;
}

/* Declustered: the physical pool disk a chunk-aligned bypass READ of this
 * logical sector is served from — the forward map for the slot's group
 * column, then the READ-side redirect chain (the same map the stripe path's
 * endio rdev lookups and csum keying use; safe against concurrent mark
 * movement by the monotone-mark/quiesced-retreat argument there, and the
 * degraded==0 bypass gate means an active assignment is never in the way
 * in practice).  Identity (== slot) on non-declustered arrays. */
static inline int raidkm_dcl_read_pdisk(struct r5conf *conf, sector_t logical,
					sector_t member_sector, int slot)
{
	struct dcl_geom *ge;
	sector_t row;
	int disk;

	if (!conf->dcl)
		return slot;
	row = member_sector;
	sector_div(row, conf->chunk_sectors);
	ge = raidkm_dcl_geom_for_row(conf, row);
	disk = dcl_disk(ge, row,
			raidkm_dcl_group_of(conf, logical, 0) * ge->g + slot);
	return raidkm_dcl_redirect(conf, disk, row, false);
}

static inline void lock_device_hash_lock(struct r5conf *conf, int hash)
	__acquires(&conf->device_lock)
{
	spin_lock_irq(conf->hash_locks + hash);
	spin_lock(&conf->device_lock);
}

static inline void unlock_device_hash_lock(struct r5conf *conf, int hash)
	__releases(&conf->device_lock)
{
	spin_unlock(&conf->device_lock);
	spin_unlock_irq(conf->hash_locks + hash);
}

static inline void lock_all_device_hash_locks_irq(struct r5conf *conf)
	__acquires(&conf->device_lock)
{
	int i;
	spin_lock_irq(conf->hash_locks);
	for (i = 1; i < NR_STRIPE_HASH_LOCKS; i++)
		spin_lock_nest_lock(conf->hash_locks + i, conf->hash_locks);
	spin_lock(&conf->device_lock);
}

static inline void unlock_all_device_hash_locks_irq(struct r5conf *conf)
	__releases(&conf->device_lock)
{
	int i;
	spin_unlock(&conf->device_lock);
	for (i = NR_STRIPE_HASH_LOCKS - 1; i; i--)
		spin_unlock(conf->hash_locks + i);
	spin_unlock_irq(conf->hash_locks);
}

/*
 * raid_km redesign helpers.  is_raidkm() / is_parity_disk() and the
 * slot-mapping inlines (raidkm_parity_slot/data_slot/data_index/matrix_row)
 * live in raid_km.h so raid_km-ppl.c can share them.
 *
 * for_each_intermediate_parity() — iterate the physical slots of the
 *   parity indices strictly between the first (pd_idx, index 0) and the
 *   last (qd_idx, index m-1).  (slot) receives the physical slot and (j)
 *   the parity index; the caller supplies both as loop variables.  Empty
 *   loop for raid4/5/6 and for raidkm at m=2.  Wrap-aware (via
 *   raidkm_parity_slot) so it is correct under the rotating layout where
 *   the parity block wraps past disk N-1.  Used by sites that already
 *   handle pd_idx and qd_idx explicitly and just need to fan out the same
 *   handling over the m > 2 intermediates.
 */
#define for_each_intermediate_parity(sh, slot, j) \
	for ((j) = 1, (slot) = raidkm_parity_slot((sh), 1); \
	     (j) < raidkm_sh_m(sh) - 1; \
	     (j)++, (slot) = raidkm_parity_slot((sh), (j)))

/*
 * raidkm: are all intermediate parity slots safe for the stripe to
 * be released (clean_event-ready)?  "Safe" means write completed
 * (!LOCKED) and either holds valid parity (UPTODATE) or was
 * discarded.  A failed slot is implicitly safe — we can't be
 * waiting on a write to it.  Returns true for non-raidkm configs
 * and for raidkm at m=2 (no slots between pd_idx and qd_idx).
 */
static bool intermediate_parity_writes_done(struct stripe_head *sh,
					    struct stripe_head_state *s)
{
	int p, j;

	if (!is_raidkm(sh->raid_conf))
		return true;

	for_each_intermediate_parity(sh, p, j) {
		struct r5dev *dev = &sh->dev[p];

		/*
		 * A failed slot is implicitly safe — its write was skipped, so
		 * we can't be waiting on it.  A failed disk is exactly one that
		 * is not Insync; checking failed_num[0..1] (a raid6 two-failure
		 * idiom) misses the 3rd+ failure, so an intermediate parity
		 * slot at failed_num[2] would be treated as a still-pending
		 * write and wedge the stripe.
		 */
		if (!test_bit(R5_Insync, &dev->flags))
			continue;
		if (test_bit(R5_LOCKED, &dev->flags) ||
		    (!test_bit(R5_UPTODATE, &dev->flags) &&
		     !test_bit(R5_Discard, &dev->flags)))
			return false;
	}
	return true;
}

/* Find first data disk in a raid6 stripe */
static inline int raid6_d0(struct stripe_head *sh)
{
	if (sh->ddf_layout)
		/* ddf always start from first device */
		return 0;
	/* md starts just after Q block */
	if (sh->qd_idx == sh->disks - 1)
		return 0;
	else
		return sh->qd_idx + 1;
}
static inline int raid6_next_disk(int disk, int raid_disks)
{
	disk++;
	return (disk < raid_disks) ? disk : 0;
}

/* When walking through the disks in a raid5, starting at raid6_d0,
 * We need to map each disk to a 'slot', where the data disks are slot
 * 0 .. raid_disks-3, the parity disk is raid_disks-2 and the Q disk
 * is raid_disks-1.  This help does that mapping.
 */
static int raid6_idx_to_slot(int idx, struct stripe_head *sh,
			     int *count, int syndrome_disks)
{
	int slot = *count;

	if (sh->ddf_layout)
		(*count)++;
	if (idx == sh->pd_idx)
		return syndrome_disks;
	if (idx == sh->qd_idx)
		return syndrome_disks + 1;
	if (!sh->ddf_layout)
		(*count)++;
	return slot;
}

static void print_raid5_conf(struct r5conf *conf);

static int stripe_operations_active(struct stripe_head *sh)
{
	return sh->check_state || sh->reconstruct_state ||
	       test_bit(STRIPE_BIOFILL_RUN, &sh->state) ||
	       test_bit(STRIPE_COMPUTE_RUN, &sh->state);
}

static bool stripe_is_lowprio(struct stripe_head *sh)
{
	return (test_bit(STRIPE_R5C_FULL_STRIPE, &sh->state) ||
		test_bit(STRIPE_R5C_PARTIAL_STRIPE, &sh->state)) &&
	       !test_bit(STRIPE_R5C_CACHING, &sh->state);
}

static void raid5_wakeup_stripe_thread(struct stripe_head *sh)
	__must_hold(&sh->raid_conf->device_lock)
{
	struct r5conf *conf = sh->raid_conf;
	struct r5worker_group *group;
	int thread_cnt;
	int i, cpu = sh->cpu;

	if (!cpu_online(cpu)) {
		cpu = cpumask_any(cpu_online_mask);
		sh->cpu = cpu;
	}

	if (list_empty(&sh->lru)) {
		struct r5worker_group *group;
		group = conf->worker_groups + cpu_to_group(cpu);
		if (stripe_is_lowprio(sh))
			list_add_tail(&sh->lru, &group->loprio_list);
		else
			list_add_tail(&sh->lru, &group->handle_list);
		group->stripes_cnt++;
		sh->group = group;
	}

	if (conf->worker_cnt_per_group == 0) {
		md_wakeup_thread(conf->mddev->thread);
		return;
	}

	group = conf->worker_groups + cpu_to_group(sh->cpu);

	group->workers[0].working = true;
	/* at least one worker should run to avoid race */
	queue_work_on(sh->cpu, raid5_wq, &group->workers[0].work);

	thread_cnt = group->stripes_cnt / MAX_STRIPE_BATCH - 1;
	/* wakeup more workers */
	for (i = 1; i < conf->worker_cnt_per_group && thread_cnt > 0; i++) {
		if (group->workers[i].working == false) {
			group->workers[i].working = true;
			queue_work_on(sh->cpu, raid5_wq,
				      &group->workers[i].work);
			thread_cnt--;
		}
	}
}

static void do_release_stripe(struct r5conf *conf, struct stripe_head *sh,
			      struct list_head *temp_inactive_list)
	__must_hold(&conf->device_lock)
{
	int i;
	int injournal = 0;	/* number of date pages with R5_InJournal */

	BUG_ON(!list_empty(&sh->lru));
	BUG_ON(atomic_read(&conf->active_stripes)==0);

	if (r5c_is_writeback(conf->log))
		for (i = sh->disks; i--; )
			if (test_bit(R5_InJournal, &sh->dev[i].flags))
				injournal++;
	/*
	 * In the following cases, the stripe cannot be released to cached
	 * lists. Therefore, we make the stripe write out and set
	 * STRIPE_HANDLE:
	 *   1. when quiesce in r5c write back;
	 *   2. when resync is requested fot the stripe.
	 */
	if (test_bit(STRIPE_SYNC_REQUESTED, &sh->state) ||
	    (conf->quiesce && r5c_is_writeback(conf->log) &&
	     !test_bit(STRIPE_HANDLE, &sh->state) && injournal != 0)) {
		if (test_bit(STRIPE_R5C_CACHING, &sh->state))
			r5c_make_stripe_write_out(sh);
		set_bit(STRIPE_HANDLE, &sh->state);
	}

	if (test_bit(STRIPE_HANDLE, &sh->state)) {
		/*
		 * A stripe the sync thread is waiting on must not wait for the
		 * preread throttle.  delayed_list is only activated once
		 * preread_active_stripes falls below IO_THRESHOLD, which a
		 * saturating small-write load can keep from happening for
		 * minutes; md_do_sync() meanwhile waits for recovery_active to
		 * drain, so one DELAYED stripe that also carries a sync request
		 * stops the whole resync/recovery (measured: recovery_active
		 * pinned at one stripe for 15-160 s under 4 KiB random writes,
		 * stripe state HANDLE|SYNC_REQUESTED|DELAYED, never handled).
		 */
		if (test_bit(STRIPE_DELAYED, &sh->state) &&
		    !test_bit(STRIPE_PREREAD_ACTIVE, &sh->state) &&
		    !test_bit(STRIPE_SYNC_REQUESTED, &sh->state) &&
		    !test_bit(STRIPE_SYNCING, &sh->state)) {
			sh->delayed_since = jiffies;
			atomic64_inc(&conf->delayed_parked);
			list_add_tail(&sh->lru, &conf->delayed_list);
		}
		else if (test_bit(STRIPE_BIT_DELAY, &sh->state) &&
			   sh->bm_seq - conf->seq_write > 0)
			list_add_tail(&sh->lru, &conf->bitmap_list);
		else {
			clear_bit(STRIPE_DELAYED, &sh->state);
			clear_bit(STRIPE_BIT_DELAY, &sh->state);
			if (conf->worker_cnt_per_group == 0) {
				if (stripe_is_lowprio(sh))
					list_add_tail(&sh->lru,
							&conf->loprio_list);
				else
					list_add_tail(&sh->lru,
							&conf->handle_list);
			} else {
				raid5_wakeup_stripe_thread(sh);
				return;
			}
		}
		md_wakeup_thread(conf->mddev->thread);
	} else {
		BUG_ON(stripe_operations_active(sh));
		if (test_and_clear_bit(STRIPE_PREREAD_ACTIVE, &sh->state))
			if (atomic_dec_return(&conf->preread_active_stripes)
			    < IO_THRESHOLD)
				md_wakeup_thread(conf->mddev->thread);
		atomic_dec(&conf->active_stripes);
		if (!test_bit(STRIPE_EXPANDING, &sh->state)) {
			if (!r5c_is_writeback(conf->log))
				list_add_tail(&sh->lru, temp_inactive_list);
			else {
				WARN_ON(test_bit(R5_InJournal, &sh->dev[sh->pd_idx].flags));
				if (injournal == 0)
					list_add_tail(&sh->lru, temp_inactive_list);
				else if (injournal == conf->raid_disks - conf->max_degraded) {
					/* full stripe */
					if (!test_and_set_bit(STRIPE_R5C_FULL_STRIPE, &sh->state))
						atomic_inc(&conf->r5c_cached_full_stripes);
					if (test_and_clear_bit(STRIPE_R5C_PARTIAL_STRIPE, &sh->state))
						atomic_dec(&conf->r5c_cached_partial_stripes);
					list_add_tail(&sh->lru, &conf->r5c_full_stripe_list);
					r5c_check_cached_full_stripe(conf);
				} else
					/*
					 * STRIPE_R5C_PARTIAL_STRIPE is set in
					 * r5c_try_caching_write(). No need to
					 * set it again.
					 */
					list_add_tail(&sh->lru, &conf->r5c_partial_stripe_list);
			}
		}
	}
}

static void __release_stripe(struct r5conf *conf, struct stripe_head *sh,
			     struct list_head *temp_inactive_list)
	__must_hold(&conf->device_lock)
{
	if (atomic_dec_and_test(&sh->count))
		do_release_stripe(conf, sh, temp_inactive_list);
}

/*
 * @hash could be NR_STRIPE_HASH_LOCKS, then we have a list of inactive_list
 *
 * Be careful: Only one task can add/delete stripes from temp_inactive_list at
 * given time. Adding stripes only takes device lock, while deleting stripes
 * only takes hash lock.
 */
static void release_inactive_stripe_list(struct r5conf *conf,
					 struct list_head *temp_inactive_list,
					 int hash)
{
	int size;
	bool do_wakeup = false;
	unsigned long flags;

	if (hash == NR_STRIPE_HASH_LOCKS) {
		size = NR_STRIPE_HASH_LOCKS;
		hash = NR_STRIPE_HASH_LOCKS - 1;
	} else
		size = 1;
	while (size) {
		struct list_head *list = &temp_inactive_list[size - 1];

		/*
		 * We don't hold any lock here yet, raid5_get_active_stripe() might
		 * remove stripes from the list
		 */
		if (!list_empty_careful(list)) {
			struct stripe_head *sh;

			spin_lock_irqsave(conf->hash_locks + hash, flags);
			if (list_empty(conf->inactive_list + hash) &&
			    !list_empty(list))
				atomic_dec(&conf->empty_inactive_list_nr);
			/*
			 * Mark each stripe ON_INACTIVE_LIST before the splice
			 * so find_get_stripe()'s lockless rescue path can
			 * tell that sh->lru is now on inactive_list[hash]
			 * (protected by hash_locks[hash]) versus still on
			 * temp_inactive_list (protected by device_lock).
			 * Both list states have count==0 and !STRIPE_HANDLE,
			 * so the bit is the only safe distinguisher.
			 */
			list_for_each_entry(sh, list, lru)
				set_bit(STRIPE_ON_INACTIVE_LIST, &sh->state);
			list_splice_tail_init(list, conf->inactive_list + hash);
			do_wakeup = true;
			spin_unlock_irqrestore(conf->hash_locks + hash, flags);
		}
		size--;
		hash--;
	}

	if (do_wakeup) {
		wake_up(&conf->wait_for_stripe);
		if (atomic_read(&conf->active_stripes) == 0)
			wake_up(&conf->wait_for_quiescent);
		if (conf->retry_read_aligned)
			md_wakeup_thread(conf->mddev->thread);
	}
}

static int release_stripe_list(struct r5conf *conf,
			       struct list_head *temp_inactive_list)
	__must_hold(&conf->device_lock)
{
	struct stripe_head *sh, *t;
	int count = 0;
	struct llist_node *head;

	head = llist_del_all(&conf->released_stripes);
	head = llist_reverse_order(head);
	llist_for_each_entry_safe(sh, t, head, release_list) {
		int hash;

		/* sh could be readded after STRIPE_ON_RELEASE_LIST is cleard */
		smp_mb();
		clear_bit(STRIPE_ON_RELEASE_LIST, &sh->state);
		/*
		 * Don't worry the bit is set here, because if the bit is set
		 * again, the count is always > 1. This is true for
		 * STRIPE_ON_UNPLUG_LIST bit too.
		 */
		hash = sh->hash_lock_index;
		__release_stripe(conf, sh, &temp_inactive_list[hash]);
		count++;
	}

	return count;
}

void raid5_release_stripe(struct stripe_head *sh)
{
	struct r5conf *conf = sh->raid_conf;
	unsigned long flags;
	struct list_head list;
	int hash;
	bool wakeup;

	/* Avoid release_list until the last reference.
	 */
	if (atomic_add_unless(&sh->count, -1, 1))
		return;

	if (unlikely(!conf->mddev->thread) ||
		test_and_set_bit(STRIPE_ON_RELEASE_LIST, &sh->state))
		goto slow_path;
	wakeup = llist_add(&sh->release_list, &conf->released_stripes);
	if (wakeup)
		md_wakeup_thread(conf->mddev->thread);
	return;
slow_path:
	/* we are ok here if STRIPE_ON_RELEASE_LIST is set or not */
	if (atomic_dec_and_lock_irqsave(&sh->count, &conf->device_lock, flags)) {
		INIT_LIST_HEAD(&list);
		hash = sh->hash_lock_index;
		do_release_stripe(conf, sh, &list);
		spin_unlock_irqrestore(&conf->device_lock, flags);
		release_inactive_stripe_list(conf, &list, hash);
	}
}

static inline void remove_hash(struct stripe_head *sh)
{
	pr_debug("remove_hash(), stripe %llu\n",
		(unsigned long long)sh->sector);

	hlist_del_init(&sh->hash);
}

static inline void insert_hash(struct r5conf *conf, struct stripe_head *sh)
{
	struct hlist_head *hp = stripe_hash(conf, sh->sector, sh->dcl_group);

	pr_debug("insert_hash(), stripe %llu\n",
		(unsigned long long)sh->sector);

	hlist_add_head(&sh->hash, hp);
}

/* find an idle stripe, make sure it is unhashed, and return it. */
static struct stripe_head *get_free_stripe(struct r5conf *conf, int hash)
{
	struct stripe_head *sh = NULL;
	struct list_head *first;

	if (list_empty(conf->inactive_list + hash))
		goto out;
	first = (conf->inactive_list + hash)->next;
	sh = list_entry(first, struct stripe_head, lru);
	list_del_init(first);
	clear_bit(STRIPE_ON_INACTIVE_LIST, &sh->state);
	remove_hash(sh);
	atomic_inc(&conf->active_stripes);
	BUG_ON(hash != sh->hash_lock_index);
	if (list_empty(conf->inactive_list + hash))
		atomic_inc(&conf->empty_inactive_list_nr);
out:
	return sh;
}

#if PAGE_SIZE != DEFAULT_STRIPE_SIZE
static void free_stripe_pages(struct stripe_head *sh)
{
	int i;
	struct page *p;

	/* Have not allocate page pool */
	if (!sh->pages)
		return;

	for (i = 0; i < sh->nr_pages; i++) {
		p = sh->pages[i];
		if (p)
			put_page(p);
		sh->pages[i] = NULL;
	}
}

static int alloc_stripe_pages(struct stripe_head *sh, gfp_t gfp)
{
	int i;
	struct page *p;

	for (i = 0; i < sh->nr_pages; i++) {
		/* The page have allocated. */
		if (sh->pages[i])
			continue;

		p = alloc_page(gfp);
		if (!p) {
			free_stripe_pages(sh);
			return -ENOMEM;
		}
		sh->pages[i] = p;
	}
	return 0;
}

static int
init_stripe_shared_pages(struct stripe_head *sh, struct r5conf *conf, int disks)
{
	int nr_pages, cnt;

	if (sh->pages)
		return 0;

	/* Each of the sh->dev[i] need one conf->stripe_size */
	cnt = PAGE_SIZE / conf->stripe_size;
	nr_pages = (disks + cnt - 1) / cnt;

	sh->pages = kcalloc(nr_pages, sizeof(struct page *), GFP_KERNEL);
	if (!sh->pages)
		return -ENOMEM;
	sh->nr_pages = nr_pages;
	sh->stripes_per_page = cnt;
	return 0;
}
#endif

static void shrink_buffers(struct stripe_head *sh)
{
	int i;
	int num = sh->raid_conf->pool_size;

#if PAGE_SIZE == DEFAULT_STRIPE_SIZE
	for (i = 0; i < num ; i++) {
		struct page *p;

		WARN_ON(sh->dev[i].page != sh->dev[i].orig_page);
		p = sh->dev[i].page;
		if (!p)
			continue;
		sh->dev[i].page = NULL;
		put_page(p);
	}
#else
	for (i = 0; i < num; i++)
		sh->dev[i].page = NULL;
	free_stripe_pages(sh); /* Free pages */
#endif
}

static int grow_buffers(struct stripe_head *sh, gfp_t gfp)
{
	int i;
	int num = sh->raid_conf->pool_size;

#if PAGE_SIZE == DEFAULT_STRIPE_SIZE
	for (i = 0; i < num; i++) {
		struct page *page;

		if (!(page = alloc_page(gfp))) {
			return 1;
		}
		sh->dev[i].page = page;
		sh->dev[i].orig_page = page;
		sh->dev[i].offset = 0;
	}
#else
	if (alloc_stripe_pages(sh, gfp))
		return -ENOMEM;

	for (i = 0; i < num; i++) {
		sh->dev[i].page = raid5_get_dev_page(sh, i);
		sh->dev[i].orig_page = sh->dev[i].page;
		sh->dev[i].offset = raid5_get_page_offset(sh, i);
	}
#endif
	return 0;
}

static void stripe_set_idx(sector_t stripe, struct r5conf *conf, int previous,
			    struct stripe_head *sh);

static void init_stripe(struct stripe_head *sh, sector_t sector, int previous,
			int dcl_group)
{
	struct r5conf *conf = sh->raid_conf;
	int i, seq;

	sh->dcl_group = dcl_group;

	BUG_ON(atomic_read(&sh->count) != 0);
	BUG_ON(test_bit(STRIPE_HANDLE, &sh->state));
	BUG_ON(stripe_operations_active(sh));
	BUG_ON(sh->batch_head);

	pr_debug("init_stripe called, stripe %llu\n",
		(unsigned long long)sector);
retry:
	seq = read_seqcount_begin(&conf->gen_lock);
	sh->generation = conf->generation - previous;
	/* Declustered: the stripe spans one GROUP; during a g-changing reshape
	 * an un-migrated-region stripe (previous) is built at the OLD group
	 * width — sh->disks then discriminates the two geometries for every
	 * later accessor (raidkm_sh_dcl_prev).  prev_dcl->g == dcl->g for
	 * pool expansion / spare-count, so `previous` is dimension-neutral
	 * there, exactly as before. */
	if (conf->dcl) {
		struct dcl_geom *ge = previous ? READ_ONCE(conf->prev_dcl)
					       : NULL;

		sh->disks = (int)((ge ?: conf->dcl)->g);
	} else {
		sh->disks = previous ? conf->previous_raid_disks
				     : conf->raid_disks;
	}
	sh->sector = sector;
	stripe_set_idx(sector, conf, previous, sh);
	sh->state = 0;

	for (i = sh->disks; i--; ) {
		struct r5dev *dev = &sh->dev[i];

		if (dev->toread || dev->read || dev->towrite || dev->written ||
		    test_bit(R5_LOCKED, &dev->flags)) {
			pr_err("sector=%llx i=%d %p %p %p %p %d\n",
			       (unsigned long long)sh->sector, i, dev->toread,
			       dev->read, dev->towrite, dev->written,
			       test_bit(R5_LOCKED, &dev->flags));
			WARN_ON(1);
		}
		dev->flags = 0;
		dev->sector = raid5_compute_blocknr(sh, i, previous);
	}
	if (read_seqcount_retry(&conf->gen_lock, seq))
		goto retry;
	sh->overwrite_disks = 0;
	insert_hash(conf, sh);
	sh->cpu = smp_processor_id();
	set_bit(STRIPE_BATCH_READY, &sh->state);
}

static struct stripe_head *__find_stripe(struct r5conf *conf, sector_t sector,
					 short generation, int dcl_group)
{
	struct stripe_head *sh;

	pr_debug("__find_stripe, sector %llu\n", (unsigned long long)sector);
	hlist_for_each_entry(sh, stripe_hash(conf, sector, dcl_group), hash)
		if (sh->sector == sector && sh->generation == generation &&
		    sh->dcl_group == dcl_group)
			return sh;
	pr_debug("__stripe %llu not in cache\n", (unsigned long long)sector);
	return NULL;
}

static struct stripe_head *find_get_stripe(struct r5conf *conf,
		sector_t sector, short generation, int hash, int dcl_group)
{
	int inc_empty_inactive_list_flag;
	struct stripe_head *sh;

	sh = __find_stripe(conf, sector, generation, dcl_group);
	if (!sh)
		return NULL;

	if (atomic_inc_not_zero(&sh->count))
		return sh;

	/*
	 * Fast rescue: count is zero AND STRIPE_ON_INACTIVE_LIST is set,
	 * which means sh->lru is sitting on inactive_list[hash].  That
	 * bucket is protected by hash_locks[hash], which the caller
	 * already holds, so we can unlink without taking device_lock.
	 *
	 * The bit is set in release_inactive_stripe_list() right before
	 * the splice from temp_inactive_list and cleared by both
	 * get_free_stripe() and the unlink below — both under
	 * hash_locks[hash], so the read here is consistent with the
	 * actual list location.
	 *
	 * Earlier (commit 0706ca7, reverted in dc17c72) this fast path
	 * relied only on count==0 + !STRIPE_HANDLE + !STRIPE_EXPANDING,
	 * which doesn't disambiguate inactive_list[hash] from the
	 * temp_inactive_list staging area still owned by device_lock.
	 * That race tripped __list_add_valid_or_report under load.
	 * The flag is what avoids that race.
	 */
	if (test_bit(STRIPE_ON_INACTIVE_LIST, &sh->state) &&
	    !atomic_read(&sh->count)) {
		atomic_inc(&conf->active_stripes);
		if (list_is_singular(conf->inactive_list + hash))
			atomic_inc(&conf->empty_inactive_list_nr);
		list_del_init(&sh->lru);
		clear_bit(STRIPE_ON_INACTIVE_LIST, &sh->state);
		if (sh->group) {
			sh->group->stripes_cnt--;
			sh->group = NULL;
		}
		atomic_inc(&sh->count);
		return sh;
	}

	/*
	 * Slow path. The reference count is zero which means the stripe
	 * must be on a list (sh->lru) other than inactive_list[hash] —
	 * handle_list, delayed_list, r5c lists, sync_pool, or still on
	 * temp_inactive_list under device_lock.  All of those need
	 * device_lock to safely unlink.
	 */

	spin_lock(&conf->device_lock);
	if (!atomic_read(&sh->count)) {
		if (!test_bit(STRIPE_HANDLE, &sh->state))
			atomic_inc(&conf->active_stripes);
		BUG_ON(list_empty(&sh->lru) &&
		       !test_bit(STRIPE_EXPANDING, &sh->state));
		inc_empty_inactive_list_flag = 0;
		if (!list_empty(conf->inactive_list + hash))
			inc_empty_inactive_list_flag = 1;
		list_del_init(&sh->lru);
		clear_bit(STRIPE_ON_INACTIVE_LIST, &sh->state);
		if (list_empty(conf->inactive_list + hash) &&
		    inc_empty_inactive_list_flag)
			atomic_inc(&conf->empty_inactive_list_nr);
		if (sh->group) {
			sh->group->stripes_cnt--;
			sh->group = NULL;
		}
	}
	atomic_inc(&sh->count);
	spin_unlock(&conf->device_lock);

	return sh;
}

/*
 * Need to check if array has failed when deciding whether to:
 *  - start an array
 *  - remove non-faulty devices
 *  - add a spare
 *  - allow a reshape
 * This determination is simple when no reshape is happening.
 * However if there is a reshape, we need to carefully check
 * both the before and after sections.
 * This is because some failed devices may only affect one
 * of the two sections, and some non-in_sync devices may
 * be insync in the section most affected by failed devices.
 *
 * Most calls to this function hold &conf->device_lock. Calls
 * in raid5_run() do not require the lock as no other threads
 * have been started yet.
 */
int raid5_calc_degraded(struct r5conf *conf)
{
	int degraded, degraded2;
	int i;

	degraded = 0;
	for (i = 0; i < conf->previous_raid_disks; i++) {
		struct md_rdev *rdev = READ_ONCE(conf->disks[i].rdev);

		if (rdev && test_bit(Faulty, &rdev->flags))
			rdev = READ_ONCE(conf->disks[i].replacement);
		if (!rdev || test_bit(Faulty, &rdev->flags))
			degraded++;
		else if (test_bit(In_sync, &rdev->flags))
			;
		else
			/* not in-sync or faulty.
			 * If the reshape increases the number of devices,
			 * this is being recovered by the reshape, so
			 * this 'previous' section is not in_sync.
			 * If the number of devices is being reduced however,
			 * the device can only be part of the array if
			 * we are reverting a reshape, so this section will
			 * be in-sync.
			 */
			if (conf->raid_disks >= conf->previous_raid_disks)
				degraded++;
	}
	if (conf->raid_disks == conf->previous_raid_disks)
		return degraded;
	degraded2 = 0;
	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rdev = READ_ONCE(conf->disks[i].rdev);

		if (rdev && test_bit(Faulty, &rdev->flags))
			rdev = READ_ONCE(conf->disks[i].replacement);
		if (!rdev || test_bit(Faulty, &rdev->flags))
			degraded2++;
		else if (test_bit(In_sync, &rdev->flags))
			;
		else
			/* not in-sync or faulty.
			 * If reshape increases the number of devices, this
			 * section has already been recovered, else it
			 * almost certainly hasn't.
			 */
			if (conf->raid_disks <= conf->previous_raid_disks)
				degraded2++;
	}
	if (degraded2 > degraded)
		return degraded2;
	return degraded;
}

static bool has_failed(struct r5conf *conf)
{
	int degraded = conf->mddev->degraded;
	int limit = conf->max_degraded;

	if (test_bit(MD_BROKEN, &conf->mddev->flags))
		return true;

	if (conf->mddev->reshape_position != MaxSector) {
		degraded = raid5_calc_degraded(conf);
		/*
		 * Mid m-CHANGING reshape (add-parity, remove-parity) the
		 * array's true tolerance is the WEAKER side's parity count:
		 * un-migrated rows still hold old_m parities during an
		 * add-parity, migrated rows already hold only new_m during a
		 * remove-parity.  max_degraded is max(old,new) — right for
		 * buffer sizing, over-accepting for failure tolerance.
		 * prev_m == m for every non-m-changing reshape, so this is a
		 * no-op there.
		 */
		if (is_raidkm(conf))
			limit = min_t(int, conf->prev_m, conf->m);
	}

	return degraded > limit;
}

enum stripe_result {
	STRIPE_SUCCESS = 0,
	STRIPE_RETRY,
	STRIPE_SCHEDULE_AND_RETRY,
	STRIPE_FAIL,
	STRIPE_WAIT_RESHAPE,
};

struct stripe_request_ctx {
	/* a reference to the last stripe_head for batching */
	struct stripe_head *batch_last;

	/* first sector in the request */
	sector_t first_sector;

	/* last sector in the request */
	sector_t last_sector;

	/* the request had REQ_PREFLUSH, cleared after the first stripe_head */
	bool do_flush;

	/*
	 * bitmap to track stripe sectors that have been added to stripes;
	 * sized by raid5_create_ctx_pool() for the array's largest bio, plus
	 * one for an unaligned one
	 */
	unsigned long sectors_to_do[];
};

/*
 * Block until another thread clears R5_INACTIVE_BLOCKED or
 * there are fewer than 3/4 the maximum number of active stripes
 * and there is an inactive stripe available.
 */
static bool is_inactive_blocked(struct r5conf *conf, int hash)
{
	if (list_empty(conf->inactive_list + hash))
		return false;

	if (!test_bit(R5_INACTIVE_BLOCKED, &conf->cache_state))
		return true;

	return (atomic_read(&conf->active_stripes) <
		(conf->max_nr_stripes * 3 / 4));
}

struct stripe_head *raid5_get_active_stripe(struct r5conf *conf,
		struct stripe_request_ctx *ctx, sector_t sector,
		int dcl_group, unsigned int flags)
{
	struct stripe_head *sh;
	int hash = stripe_hash_locks_hash(conf, sector, dcl_group);
	int previous = !!(flags & R5_GAS_PREVIOUS);
	bool row_waited = false;

	pr_debug("get_stripe, sector %llu\n", (unsigned long long)sector);

	spin_lock_irq(conf->hash_locks + hash);

	for (;;) {
		if (!(flags & R5_GAS_NOQUIESCE) && conf->quiesce) {
			/*
			 * Must release the reference to batch_last before
			 * waiting, on quiesce, otherwise the batch_last will
			 * hold a reference to a stripe and raid5_quiesce()
			 * will deadlock waiting for active_stripes to go to
			 * zero.
			 */
			if (ctx && ctx->batch_last) {
				raid5_release_stripe(ctx->batch_last);
				ctx->batch_last = NULL;
			}

			wait_event_lock_irq(conf->wait_for_quiescent,
					    !conf->quiesce,
					    *(conf->hash_locks + hash));
		}

		/*
		 * A full-row write owns this stripe's row and is writing its
		 * members underneath the cache: wait for it, as for a quiesce
		 * (raidkm_row_write_prep walks the row under this lock).
		 */
		if (unlikely(raidkm_row_wlocked(conf, sector, dcl_group))) {
			if (flags & R5_GAS_NOBLOCK) {
				sh = NULL;
				break;
			}
			if (ctx && ctx->batch_last) {
				raid5_release_stripe(ctx->batch_last);
				ctx->batch_last = NULL;
			}
			raidkm_row_wwant(conf, sector);
			row_waited = true;
			wait_event_lock_irq(conf->row_write_wait,
					    !raidkm_row_wlocked(conf, sector,
								dcl_group),
					    *(conf->hash_locks + hash));
			continue;
		}

		sh = find_get_stripe(conf, sector, conf->generation - previous,
				     hash, dcl_group);
		if (sh)
			break;

		if (!test_bit(R5_INACTIVE_BLOCKED, &conf->cache_state)) {
			sh = get_free_stripe(conf, hash);
			if (sh) {
				r5c_check_stripe_cache_usage(conf);
				init_stripe(sh, sector, previous, dcl_group);
				atomic_inc(&sh->count);
				break;
			}

			if (!test_bit(R5_DID_ALLOC, &conf->cache_state))
				set_bit(R5_ALLOC_MORE, &conf->cache_state);
		}

		if (flags & R5_GAS_NOBLOCK)
			break;

		set_bit(R5_INACTIVE_BLOCKED, &conf->cache_state);
		r5l_wake_reclaim(conf->log, 0);

		/* release batch_last before wait to avoid risk of deadlock */
		if (ctx && ctx->batch_last) {
			raid5_release_stripe(ctx->batch_last);
			ctx->batch_last = NULL;
		}

		wait_event_lock_irq(conf->wait_for_stripe,
				    is_inactive_blocked(conf, hash),
				    *(conf->hash_locks + hash));
		clear_bit(R5_INACTIVE_BLOCKED, &conf->cache_state);
	}

	/* we waited for a row write and hold a stripe of the row now: a row
	 * write finds it in use from here, so the grace can go */
	if (unlikely(row_waited) && sh)
		raidkm_row_wgot(conf, sector);
	spin_unlock_irq(conf->hash_locks + hash);
	return sh;
}

static bool is_full_stripe_write(struct stripe_head *sh)
{
	int data_disks = sh->disks - raidkm_sh_m(sh);

	BUG_ON(sh->overwrite_disks > data_disks);
	return sh->overwrite_disks == data_disks;
}

static void lock_two_stripes(struct stripe_head *sh1, struct stripe_head *sh2)
		__acquires(&sh1->stripe_lock)
		__acquires(&sh2->stripe_lock)
{
	if (sh1 > sh2) {
		spin_lock_irq(&sh2->stripe_lock);
		spin_lock_nested(&sh1->stripe_lock, 1);
	} else {
		spin_lock_irq(&sh1->stripe_lock);
		spin_lock_nested(&sh2->stripe_lock, 1);
	}
}

static void unlock_two_stripes(struct stripe_head *sh1, struct stripe_head *sh2)
		__releases(&sh1->stripe_lock)
		__releases(&sh2->stripe_lock)
{
	spin_unlock(&sh1->stripe_lock);
	spin_unlock_irq(&sh2->stripe_lock);
}

/* Only freshly new full stripe normal write stripe can be added to a batch list */
static bool stripe_can_batch(struct stripe_head *sh)
{
	struct r5conf *conf = sh->raid_conf;

	if (raid5_has_log(conf) || raid5_has_ppl(conf))
		return false;
	/* stash mode: a stripe with a live record writes through the stash */
	if (unlikely(conf->stash) &&
	    raidkm_stash_stripe_live(conf, sh->sector))
		return false;
	/* raid_km redesign: with the phase 4 routing fixes, batching is
	 * correctness-safe for m > 2 — but measurement on md-kmec-rhel10
	 * (brd ramdisks, no GFNI) shows it's 1.8x SLOWER (727 vs 1307 MiB/s
	 * on 7-disk seq write 256K iodepth=8).  Our m > 2 encode path is
	 * synchronous (no async_tx / DMA pipelining benefit), so batching
	 * only adds lock_two_stripes contention and batch_head bookkeeping
	 * with no compute parallelism to offset it.  Revisit if/when an
	 * async EC path lands.
	 *
	 * m == 2 is exempt: its parity compute routes through the stock
	 * async_gen_syndrome (raid6_call) fast path, which IS async/DMA-
	 * pipelinable, so batching pays off exactly as it does for stock
	 * raid6.  Only gate out m > 2 here.
	 *
	 * The other side of that trade is request SIZE: unbatched, an m > 2
	 * full-row write reaches the members at ~5 KiB instead of ~123 KiB
	 * (30x the requests), which on flash with a large indirection unit
	 * means the drive rewrites a whole unit per request -- in NORMAL
	 * operation, not just while degraded.
	 *
	 * The real-device A/B this comment used to wait for was run on
	 * 2026-09-21 (8+3 over NVMe, k held at 8 so k x chunk stays a power of
	 * two; same rig, same build, CPU platform flipped):
	 *
	 *   GFNI (Ice Lake)    seq write 2651 batched vs 2649 unbatched MiB/s,
	 *                      members 125.6 vs 14.8 KiB -- batching is FREE,
	 *                      and 8+3 matches 8+2 (2655-2738 MiB/s)
	 *   no GFNI (Cascade)  seq write 1416 vs 2050 MiB/s -- batching costs
	 *                      31%, and 8+3 runs at ~54% of 8+2
	 *
	 * So the cost is a property of the scalar EC path, not of batching:
	 * where the encode is fast the request size comes for nothing.  Hence
	 * the knob (sysfs rk_batch_mparity) defaults to Y. */
	if (is_raidkm(conf) && conf->m > 2 &&
	    !READ_ONCE(conf->batch_mparity))
		return false;
	return test_bit(STRIPE_BATCH_READY, &sh->state) &&
		!test_bit(STRIPE_BITMAP_PENDING, &sh->state) &&
		is_full_stripe_write(sh);
}

/* we only do back search */
static void stripe_add_to_batch_list(struct r5conf *conf,
		struct stripe_head *sh, struct stripe_head *last_sh)
{
	struct stripe_head *head;
	sector_t head_sector, tmp_sec;
	int hash;
	int dd_idx;

	/* Don't cross chunks, so stripe pd_idx/qd_idx is the same */
	tmp_sec = sh->sector;
	if (!sector_div(tmp_sec, conf->chunk_sectors))
		return;
	head_sector = sh->sector - RAID5_STRIPE_SECTORS(conf);

	/* The don't-cross-chunks guard above keeps the whole batch inside
	 * one chunk == one declustered row, so the head is the SAME group;
	 * matching sh->dcl_group is the identity discipline, not a filter. */
	if (last_sh && head_sector == last_sh->sector &&
	    sh->dcl_group == last_sh->dcl_group) {
		head = last_sh;
		atomic_inc(&head->count);
	} else {
		hash = stripe_hash_locks_hash(conf, head_sector, sh->dcl_group);
		spin_lock_irq(conf->hash_locks + hash);
		head = find_get_stripe(conf, head_sector, conf->generation,
				       hash, sh->dcl_group);
		spin_unlock_irq(conf->hash_locks + hash);
		if (!head)
			return;
		if (!stripe_can_batch(head))
			goto out;
	}

	lock_two_stripes(head, sh);
	/* clear_batch_ready clear the flag */
	if (!stripe_can_batch(head) || !stripe_can_batch(sh))
		goto unlock_out;

	if (sh->batch_head)
		goto unlock_out;

	dd_idx = 0;
	while (is_parity_disk(sh, dd_idx))
		dd_idx++;
	if (head->dev[dd_idx].towrite->bi_opf != sh->dev[dd_idx].towrite->bi_opf ||
	    bio_op(head->dev[dd_idx].towrite) != bio_op(sh->dev[dd_idx].towrite))
		goto unlock_out;

	if (head->batch_head) {
		spin_lock(&head->batch_head->batch_lock);
		/* This batch list is already running */
		if (!stripe_can_batch(head)) {
			spin_unlock(&head->batch_head->batch_lock);
			goto unlock_out;
		}
		/*
		 * We must assign batch_head of this stripe within the
		 * batch_lock, otherwise clear_batch_ready of batch head
		 * stripe could clear BATCH_READY bit of this stripe and
		 * this stripe->batch_head doesn't get assigned, which
		 * could confuse clear_batch_ready for this stripe
		 */
		sh->batch_head = head->batch_head;

		/*
		 * at this point, head's BATCH_READY could be cleared, but we
		 * can still add the stripe to batch list
		 */
		list_add(&sh->batch_list, &head->batch_list);
		spin_unlock(&head->batch_head->batch_lock);
	} else {
		head->batch_head = head;
		sh->batch_head = head->batch_head;
		spin_lock(&head->batch_lock);
		list_add_tail(&sh->batch_list, &head->batch_list);
		spin_unlock(&head->batch_lock);
	}

	if (test_and_clear_bit(STRIPE_PREREAD_ACTIVE, &sh->state))
		if (atomic_dec_return(&conf->preread_active_stripes)
		    < IO_THRESHOLD)
			md_wakeup_thread(conf->mddev->thread);

	if (test_and_clear_bit(STRIPE_BIT_DELAY, &sh->state)) {
		int seq = sh->bm_seq;
		if (test_bit(STRIPE_BIT_DELAY, &sh->batch_head->state) &&
		    sh->batch_head->bm_seq > seq)
			seq = sh->batch_head->bm_seq;
		set_bit(STRIPE_BIT_DELAY, &sh->batch_head->state);
		sh->batch_head->bm_seq = seq;
	}

	atomic_inc(&sh->count);
unlock_out:
	unlock_two_stripes(head, sh);
out:
	raid5_release_stripe(head);
}

/* Determine if 'data_offset' or 'new_data_offset' should be used
 * in this stripe_head.
 */
static int use_new_offset(struct r5conf *conf, struct stripe_head *sh)
{
	sector_t progress = conf->reshape_progress;
	/* Need a memory barrier to make sure we see the value
	 * of conf->generation, or ->data_offset that was set before
	 * reshape_progress was updated.
	 */
	smp_rmb();
	if (progress == MaxSector)
		return 0;
	if (sh->generation == conf->generation - 1)
		return 0;
	/* We are in a reshape, and this is a new-generation stripe,
	 * so use new_data_offset.
	 */
	return 1;
}

static void dispatch_bio_list(struct bio_list *tmp)
{
	struct bio *bio;

	while ((bio = bio_list_pop(tmp)))
		submit_bio_noacct(bio);
}

static int cmp_stripe(void *priv, const struct list_head *a,
		      const struct list_head *b)
{
	const struct r5pending_data *da = list_entry(a,
				struct r5pending_data, sibling);
	const struct r5pending_data *db = list_entry(b,
				struct r5pending_data, sibling);
	if (da->sector > db->sector)
		return 1;
	if (da->sector < db->sector)
		return -1;
	return 0;
}

static void dispatch_defer_bios(struct r5conf *conf, int target,
				struct bio_list *list)
{
	struct r5pending_data *data;
	struct list_head *first, *next = NULL;
	int cnt = 0;

	if (conf->pending_data_cnt == 0)
		return;

	list_sort(NULL, &conf->pending_list, cmp_stripe);

	first = conf->pending_list.next;

	/* temporarily move the head */
	if (conf->next_pending_data)
		list_move_tail(&conf->pending_list,
				&conf->next_pending_data->sibling);

	while (!list_empty(&conf->pending_list)) {
		data = list_first_entry(&conf->pending_list,
			struct r5pending_data, sibling);
		if (&data->sibling == first)
			first = data->sibling.next;
		next = data->sibling.next;

		bio_list_merge(list, &data->bios);
		list_move(&data->sibling, &conf->free_list);
		cnt++;
		if (cnt >= target)
			break;
	}
	conf->pending_data_cnt -= cnt;
	BUG_ON(conf->pending_data_cnt < 0 || cnt < target);

	if (next != &conf->pending_list)
		conf->next_pending_data = list_entry(next,
				struct r5pending_data, sibling);
	else
		conf->next_pending_data = NULL;
	/* list isn't empty */
	if (first != &conf->pending_list)
		list_move_tail(&conf->pending_list, first);
}

static void flush_deferred_bios(struct r5conf *conf)
{
	struct bio_list tmp = BIO_EMPTY_LIST;

	if (conf->pending_data_cnt == 0)
		return;

	spin_lock(&conf->pending_bios_lock);
	dispatch_defer_bios(conf, conf->pending_data_cnt, &tmp);
	BUG_ON(conf->pending_data_cnt != 0);
	spin_unlock(&conf->pending_bios_lock);

	dispatch_bio_list(&tmp);
}

static void defer_issue_bios(struct r5conf *conf, sector_t sector,
				struct bio_list *bios)
{
	struct bio_list tmp = BIO_EMPTY_LIST;
	struct r5pending_data *ent;

	spin_lock(&conf->pending_bios_lock);
	ent = list_first_entry(&conf->free_list, struct r5pending_data,
							sibling);
	list_move_tail(&ent->sibling, &conf->pending_list);
	ent->sector = sector;
	bio_list_init(&ent->bios);
	bio_list_merge(&ent->bios, bios);
	conf->pending_data_cnt++;
	if (conf->pending_data_cnt >= PENDING_IO_MAX)
		dispatch_defer_bios(conf, PENDING_IO_ONE_FLUSH, &tmp);

	spin_unlock(&conf->pending_bios_lock);

	dispatch_bio_list(&tmp);
}

static void
raid5_end_read_request(struct bio *bi);
static void
raid5_end_write_request(struct bio *bi);

/*
 * P1a native per-4KiB-block CRC-32C (in-core only).  When the native_csum
 * module param is set at array setup, conf->csum is an xarray mapping
 * (member, block) -> u32 CRC-32C.  CRCs are populated at write issue
 * (ops_run_io) and checked at read completion (raid5_end_read_request); a
 * mismatch feeds the shipped R5_IntegrityHeal reconstruction path.  Detection
 * + in-core storage only -- no on-disk region yet (that is P1b).  See
 * notes/native-checksum-p1-plan-2026-07-06.md.
 */
static bool native_csum;
module_param(native_csum, bool, 0644);
MODULE_PARM_DESC(native_csum,
	"raidkm P1a: compute/verify in-core per-4KiB CRC-32C (no persistence)");

/* A region slot of 0 means "never written" (region is zero-initialised); a block
 * whose real CRC-32C is 0 (the common all-zeroes block) must not read back as
 * absent, so a real 0 is stored as this marker and mapped back on read. */
#define RAIDKM_CSUM_ZERO_MARK	0xffffffffU
/* parked in `pending` in place of a CRC: the slot is to be emptied, a
 * block being discarded (raidkm_csum_disc; beyond any u32 CRC) */
#define RAIDKM_CSUM_PCLEAR	xa_mk_value(1UL << 32)

/* Escape encoding for the marker collision: a block whose GENUINE CRC equals
 * ZERO_MARK would round-trip as expected-0 and heal-loop on every read, so
 * every data-block CRC is folded to ZERO_MARK-1 at COMPUTATION time -- store
 * and verify sides alike, so compares still work on a single value and the
 * slot encoding above stays unambiguous.  Cost: corruption that flips a
 * block's CRC between ZERO_MARK and ZERO_MARK-1 is undetected (one value out
 * of 2^32).  A legacy slot written as raw ZERO_MARK by a pre-fold kernel
 * decodes as expected-0, mismatches once, and the heal re-stores it folded. */
static inline u32 raidkm_csum_fold(u32 crc)
{
	return crc == RAIDKM_CSUM_ZERO_MARK ? RAIDKM_CSUM_ZERO_MARK - 1 : crc;
}

/*
 * CRC-32C for the native checksums, through raidkm's own "crc32c" shash.
 * The library crc32c() is no faster where libcrc32c is built in and the
 * arch driver is a module -- RHEL 9 and 10 (LIBCRC32C=y, CRC32C_INTEL=m):
 * libcrc32c takes its transform at boot, before crc32c-intel can load, and
 * stays on the table-driven crc32c-generic for good.  A transform taken when
 * raidkm loads gets the best driver there is (crc32c-intel: crc32 + PCLMUL;
 * crc32-arm64), several times the generic rate; the checksum region and the
 * verify of every read and rebuild run on it.  Same function, same value:
 * the drivers' update is the raw CRC from the seed, as crc32c_le() is.
 * Callable in any context: crc32c-intel takes the FPU only where SIMD is
 * usable and otherwise uses the crc32 instruction.  NULL (allocation failed)
 * falls back to crc32c_le().
 */
#ifdef RAIDKM_CRC32C_LIB_ACCEL
/* the library crc32c() is the arch driver already (6.14+): nothing to pick */
static inline u32 raidkm_crc32c(u32 crc, const void *buf, unsigned int len)
{
	return crc32c_le(crc, buf, len);
}
#else
static struct crypto_shash *raidkm_crc32c_tfm;

/*
 * ext4's form (before 6.15) rather than SHASH_DESC_ON_STACK's ~400 B, which
 * would land in the endio and stripe-handling frames: the drivers' context
 * is the bare u32 CRC.  raidkm_crc32c_init() checks the context size and the
 * results against crc32c_le() before it keeps the transform.
 */
struct raidkm_crc32c_desc {
	struct shash_desc shash;
	u32 ctx;
};

static u32 raidkm_crc32c(u32 crc, const void *buf, unsigned int len)
{
	struct crypto_shash *tfm = raidkm_crc32c_tfm;

	BUILD_BUG_ON(offsetof(struct raidkm_crc32c_desc, ctx) !=
		     offsetof(struct shash_desc, __ctx));
	if (tfm) {
		struct raidkm_crc32c_desc desc;

		desc.shash.tfm = tfm;
		desc.ctx = crc;
		if (!crypto_shash_update(&desc.shash, buf, len))
			return desc.ctx;
	}
	return crc32c_le(crc, buf, len);
}
#endif

/* stash mode: the same accelerated crc32c, for ring headers only (block
 * versions are xxh64: raidkm_stash_hash) */
u32 raidkm_crc32c_buf(const void *buf, unsigned int len)
{
	return raidkm_crc32c(0, buf, len);
}

static u32 raidkm_block_crc(struct r5conf *conf, struct page *page,
			    unsigned int offset)
{
	void *addr = kmap_local_page(page);
	u32 crc = raidkm_crc32c(0, addr + offset, RAID5_STRIPE_SIZE(conf));

	kunmap_local(addr);
	return raidkm_csum_fold(crc);
}

/*
 * Native checksum, demand-paged (P3, redesigned).  The reserved region holds one
 * CRC-32C per 4 KiB block, packed RAIDKM_CSUM_PER_PAGE to a page.  A bounded LRU
 * cache of region pages is faulted in on demand, so RAM does not scale with the
 * array.  KEY RULE (learned the hard way): the md-thread stripe path NEVER does
 * region I/O -- synchronous region I/O in ops_run_io/raid5_end_read_request
 * strands in-flight stripes and hangs.  Region page FAULTS therefore only ever
 * run on the shard workqueue (a sleepable context).
 *
 * Read-first redesign (step 3): the in-core cache is AUTHORITATIVE the moment a
 * write is issued, so verification no longer depends on queue ordering and can
 * run anywhere:
 *   - store: ops_run_io computes the CRC inline; if the region page is resident
 *     the slot is written right there (raidkm_csum_store, a few ns under
 *     pg->slock); on a miss the CRC parks in the shard's `pending` xarray --
 *     which every verify path consults FIRST -- until the worker faults the
 *     page in and lands it.
 *   - verify: raid5_end_read_request tries a lock-free inline verify
 *     (raidkm_csum_peek: pending, then RCU slot read; crc32c does not sleep --
 *     dm-integrity 'I' mode verifies in end_io the same way).  A verified read
 *     proceeds with ZERO extra hops.  Only a non-resident page (or an inline
 *     mismatch) sets R5_CsumPending and defers to the shard worker.
 *   - recheck-then-heal: a fast-path mismatch is NEVER trusted -- the worker
 *     re-verifies under the shard lock (and the aligned-read bypass re-reads
 *     through the stripe cache) before a confirmed mismatch feeds the shipped
 *     R5_ReadError/R5_IntegrityHeal machinery.  This absorbs benign
 *     read-races-write windows instead of forbidding inline verify (the step-2
 *     lesson: ordering-based inline verify false-flooded; state-based + recheck
 *     is sound).
 */
struct raidkm_csum_page {
	struct page		*page;	/* the 4 KiB region page image */
	unsigned long		key;	/* (member << 40) | page_index */
	unsigned long		flags;	/* RAIDKM_CSUM_P_* (atomic bitops) */
	spinlock_t		slock;	/* slot writes vs snapshot/evict */
	struct list_head	lru;	/* raidkm_csum_cache.lru linkage */
	struct rcu_head		rcu;	/* eviction frees after lock-free
					 * readers (peek) drain */
};

/* raidkm_csum_page.flags */
#define RAIDKM_CSUM_P_DIRTY	0	/* modified since last write-back */
#define RAIDKM_CSUM_P_REBUILD	1	/* rotted on load; slots absent until a
					 * scrub/write repopulates them */
/* raidkm_csum_shard.pages mark: the page may be DIRTY (raidkm_csum_dirty) */
#define RAIDKM_CSUM_XA_DIRTY	XA_MARK_0

/* Batched region I/O: up to this many dirty pages of one shard are written
 * back as async writes at once (raidkm_csum_flush_batch), and the pages a
 * write stripe needs are read in parallel (raidkm_csum_fault_batch) --
 * instead of one synchronous FUA write per evicted page and one synchronous
 * read per fault, which made a cache smaller than the region (auto-sized
 * caches are clamped to ~1.6% of RAM) a 10x random-write cliff. */
#define RAIDKM_CSUM_WB_BATCH	64

struct raidkm_csum_wb_ent {
	struct raidkm_csum_page	*pg;
	struct md_rdev		*rdev;
	struct bio		bio;
	struct bio_vec		bvec;
};

struct raidkm_csum_wb {
	atomic_t		inflight;
	struct completion	done;
	unsigned int		nsnap;	/* snapshot pages allocated so far */
	struct page		*snap[RAIDKM_CSUM_WB_BATCH];
	struct raidkm_csum_wb_ent ent[RAIDKM_CSUM_WB_BATCH];
};

/* The cache is SHARDED by region-page index (page_index % nr_shards): a region
 * page (member,page_index) is owned by exactly one shard, so it is
 * cache-coherent (never faulted into two shards).  Shard workers do the
 * BLOCKING work only -- page faults, landing parked stores, deferred verifies;
 * the hot paths (store-on-hit, peek+inline verify) never touch the shard mutex
 * or worker.  `pending` holds stores whose region page was not resident at
 * store time; it is authoritative for those blocks until the worker lands
 * them, and every verify path checks it before the page slot. */
struct raidkm_csum_shard {
	struct raidkm_csum_cache *cache;	/* back-ptr (conf + wq) */
	struct xarray		pages;	/* key -> raidkm_csum_page* */
	struct xarray		pending;	/* pkey -> xa_mk_value(crc) */
	atomic_t		pending_nr;	/* entries in `pending` (soft cap) */
	wait_queue_head_t	pending_waitq;	/* writers throttled at the cap */
	struct page		*bounce;	/* flush snapshot (under lock) */
	struct raidkm_csum_wb	*wb;	/* batched region I/O buffers
					 * (raidkm_csum_wb_get, under lock) */
	struct mutex		lock;	/* guards pages + lru + nr + bounce + wb */
	struct list_head	lru;	/* head = most-recently-used */
	unsigned int		nr;	/* resident pages */
	unsigned int		max;	/* soft ceiling (total / nr_shards) */
	struct work_struct	work;	/* this shard's worker */
	spinlock_t		qlock;	/* guards vstripes (irq-safe: endio queues) */
	struct list_head	vstripes;	/* stripe_head.csum_list: need verify */
};

/* Soft cap on parked stores per shard.  Without it, a first-write flood over a
 * cold array parks one entry per written block (a 48 GiB prewrite measured
 * ~12.6M entries ≈ ~100 MB transient).  At the cap the WRITER is throttled
 * (see raidkm_csum_store) until the worker drains -- bounding the memory to
 * ~a few hundred KB per shard while cold pages fault in; once resident,
 * stores land directly and never park. */
#define RAIDKM_CSUM_PENDING_MAX	8192

struct raidkm_csum_cache {
	struct r5conf		*conf;	/* back-pointer for the workqueue fn */
	struct workqueue_struct	*wq;	/* shard workers; max_active = nr_shards */
	struct workqueue_struct	*abio_wq;	/* deferred bypass verifies: their
					 * own queue, so a store flood keeping
					 * every shard worker busy cannot starve
					 * them (each holds a read AND a count
					 * raid5_quiesce waits on) */
	unsigned int		nr_shards;
	/* raidkm_csum_drop_rows(): one at a time; while it runs, a page
	 * faulted in gets the slots of blocks [drop_b0, drop_b1) cleared
	 * (the disk may still hold them until the drop's writes land) */
	struct mutex		drop_mutex;
	spinlock_t		drop_lock;	/* the pair, read and set */
	unsigned long		drop_b0, drop_b1;
	/* bumped (under drop_lock) when a drop sets its range and when it
	 * clears it: a region page read that saw it change may hold CRCs
	 * the drop zeroed on disk after the read, with the range no longer
	 * there to clear them at install -- such a read is done again
	 * (raidkm_csum_drop_seq) */
	unsigned int		drop_seq;
	/* discards whose CRCs are dropped and whose stripes are not all
	 * attached yet (struct raidkm_csum_disc, raidkm_csum_in_discard()) */
	spinlock_t		disc_lock;
	struct list_head	disc;
	atomic_t		nr_disc;
	/* parked RAIDKM_CSUM_PCLEAR entries the workers have not landed:
	 * a discard attaches no stripe while there are any */
	atomic_t		nr_clear;
	wait_queue_head_t	clear_wq;
	/* region page reads (faults), pages written back, pages evicted:
	 * printed at stop when the cache evicted (a cache smaller than the
	 * region) */
	atomic64_t		nr_fault, nr_wb, nr_evict;
	/* plan A, the CRC write-back epoch (raidkm_csum_epoch_note): while
	 * RAIDKM_CSUM_EPOCH_OPEN is set, the open epoch holds one
	 * mddev->writes_pending reference, so md cannot mark the array
	 * clean; its pass (epoch_dw, raidkm_csum_epoch_fn) closes it, writes
	 * every dirty page back and only then drops the reference */
	/* read by every store, written at open and close */
	unsigned long		epoch_flags ____cacheline_aligned_in_smp;
	unsigned long		epoch_start;	/* jiffies: the open epoch opened */
	/* written by stores, at most once a jiffy each */
	unsigned long		epoch_last ____cacheline_aligned_in_smp;
	struct delayed_work	epoch_dw ____cacheline_aligned_in_smp;
	atomic64_t		nr_pass;	/* passes that closed an epoch */
	/* plan A step 2, a resync's re-derived CRCs (raidkm_csum_sync_note):
	 * while RAIDKM_CSUM_SYNC_OPEN is set, one sector is counted in
	 * mddev->recovery_active, so md moves no resync checkpoint (nor ends
	 * the resync) until sync_dw's pass has written them back */
	unsigned long		sync_flags;
	unsigned long		sync_last;	/* jiffies: the last sync pass ended */
	struct delayed_work	sync_dw;
	/* plan A step 3, the write-intent bitmap (raidkm_csum_bmh_mark): per
	 * bitmap chunk with a stored CRC, the latest epoch generation that
	 * stored there and whether bmh_work holds the chunk (xa value:
	 * gen << 2 | RAIDKM_CSUM_BMH_*); each entry pins mddev->active_io.
	 * Under bmh_lock. */
	unsigned long		epoch_gen;	/* the open (or next) epoch's */
	struct mutex		bmh_lock;
	struct xarray		bmh;
	struct work_struct	bmh_work;
	struct raidkm_csum_shard shards[];	/* flexible: nr_shards of them */
};

#define RAIDKM_CSUM_EPOCH_OPEN	0	/* an epoch is open, its ref held */
#define RAIDKM_CSUM_EPOCH_KICK	1	/* a quiesce closed one: let md retry
					 * the clean mark at its end */
#define RAIDKM_CSUM_SYNC_OPEN	0	/* sync_flags: re-derived CRCs not
					 * written back yet, a sector held */
/* bmh entry value: gen << RAIDKM_CSUM_BMH_SHIFT | flags */
#define RAIDKM_CSUM_BMH_HELD	1UL	/* bmh_work took the bitmap hold */
#define RAIDKM_CSUM_BMH_TAKING	2UL	/* bmh_work is taking it, unlocked */
#define RAIDKM_CSUM_BMH_FLAGS	3UL
#define RAIDKM_CSUM_BMH_SHIFT	2

static void raidkm_csum_epoch_note(struct r5conf *conf);
static void raidkm_csum_epoch_fn(struct work_struct *w);
static void raidkm_csum_sync_note(struct r5conf *conf);
static void raidkm_csum_sync_fn(struct work_struct *w);
static void raidkm_csum_bmh_mark(struct r5conf *conf, unsigned long blk);
static void raidkm_csum_bmh_fn(struct work_struct *w);
static void raidkm_csum_redirty(struct raidkm_csum_shard *s,
				struct raidkm_csum_page *pg);

/* A store in progress holds md's writes_pending, as a write does from
 * md_write_start() to md_write_end(): md cannot mark the array clean while
 * its CRC is in the cache only and no epoch holds it yet. */
static bool raidkm_csum_epoch_pin(struct r5conf *conf)
{
	if (!conf->csum_epoch)
		return false;
	percpu_ref_get(&conf->mddev->writes_pending);
	return true;
}

static void raidkm_csum_epoch_unpin(struct r5conf *conf, bool pin)
{
	if (pin)
		percpu_ref_put(&conf->mddev->writes_pending);
}

static unsigned int raidkm_csum_cache_pages;	/* 0 = auto-size (default) */
module_param(raidkm_csum_cache_pages, uint, 0644);
MODULE_PARM_DESC(raidkm_csum_cache_pages,
	"raidkm: max resident native-checksum region pages (soft ceiling, total); 0 = auto-size from array geometry (full region coverage, clamped to ~1.6% of RAM)");

static unsigned int raidkm_csum_shards;			/* 0 = auto (per-cpu, capped) */
module_param(raidkm_csum_shards, uint, 0644);
MODULE_PARM_DESC(raidkm_csum_shards,
	"raidkm: native-checksum cache/verify shards (0=auto); parallel verify workers");

/*
 * P2 crash consistency: true while an AUTOMATIC resync is in progress -- a
 * dirty array recovering after an unclean shutdown, or the initial --create
 * resync.  In this window the on-disk CRC region is stale (it is written only
 * on a clean stop), so verifying a read against it would false-positive; we
 * re-derive the CRC from the data now on disk instead (see the read path).
 *
 * This must be FALSE for a user check/repair scrub (MD_RECOVERY_REQUESTED) and
 * a device rebuild (MD_RECOVERY_RECOVER): a scrub verifies against the stored
 * CRC to LOCATE silent rot, and must never overwrite it, or rot detection is
 * lost.  MD_RECOVERY_CHECK implies MD_RECOVERY_REQUESTED, so !REQUESTED covers
 * both check and repair.  MD_RECOVERY_RESHAPE is a different flag (not SYNC),
 * so reshape keeps the normal verify path.
 */
static bool raidkm_csum_rederive(struct r5conf *conf)
{
	struct mddev *mddev = conf->mddev;
	unsigned long r = mddev->recovery;

	/* Also from an unclean start until a plain resync completes
	 * (csum_fullsync, raidkm_csum_epoch_run): before the resync starts
	 * (read-only or auto-read-only, delayed, frozen), or when md counted
	 * a resync as done that skipped a too-degraded array, the stored CRCs
	 * may lag the data on EVERY member, so a verify would fail good
	 * blocks (all copies "bad": EIO, bad blocks; on a read-only array the
	 * unacknowledged bad blocks block the I/O).  Reads go unverified until
	 * then (hotfix H, csum-crash-lag-2026-11-05.md).  The rule above
	 * (FALSE for check, repair and rebuild) does not hold in this state:
	 * no stored CRC can be trusted to locate rot until the resync has
	 * run, so a check, repair or rebuild before it re-derives too.  Not
	 * for a grow's new rows (recovery_cp below them, clean start): never
	 * written, they have no CRCs to lag, and the rest must stay
	 * verified. */
	if (conf->csum_epoch && READ_ONCE(conf->csum_fullsync))
		return true;
	return test_bit(MD_RECOVERY_SYNC, &r) &&
	       !test_bit(MD_RECOVERY_REQUESTED, &r) &&
	       !test_bit(MD_RECOVERY_RECOVER, &r);
}

/*
 * P1b native checksum on-disk region.  CRCs persist in a reserved region at
 * the tail of each member (from data_offset + dev_sectors to the end of the
 * device) that mdadm carves at --create and flags with RAIDKM_LAYOUT_CSUM.
 * The in-core conf->csum xarray is loaded from the region on assemble
 * (raid5_run) and flushed back on a clean stop (raid5_free), so CRCs survive a
 * remount.  Load-all/flush-all suits the region's ~0.1% size; a zero on-disk
 * slot means "never written" (left absent -> skip-verify).  Targets the 4 KiB
 * page/stripe build; PB-scale demand-paging is later work.
 */
/*
 * Region self-integrity: each 4 KiB csum page ends with an 8-byte trailer --
 * a CRC-32C over the page's CRC array plus a generation.  gen == 0 marks a page
 * that was never written (its blocks stay absent).  A non-zero gen whose
 * self_crc does not match the page content marks a rotted page: its CRCs are
 * dropped so the blocks it covers fall back to re-derive rather than
 * false-positive a heal against a corrupt stored CRC.  The generation is a
 * per-array counter (loaded as the max seen, bumped once per flush).
 */
struct raidkm_csum_trailer {
	__le32	self_crc;
	__le32	gen;
};

#define RAIDKM_CSUM_PER_PAGE \
	((PAGE_SIZE - sizeof(struct raidkm_csum_trailer)) / sizeof(__le32))
#define RAIDKM_CSUM_BODY	(RAIDKM_CSUM_PER_PAGE * sizeof(__le32))

/* Region [*start, *start+*sectors) on rdev->bdev, i.e. the tail after the data
 * area.  False if the member has no room (e.g. array not created with a
 * reserved region), in which case csum stays in-core only.
 *
 * Declustered: the one-chunk rkdcl metadata/journal reserve sits FIRST at
 * data_offset + dev_sectors (raidkm_dcl_load/journal_write depend on that
 * fixed spot); the CRC region follows it.  mdadm carves both reserves at
 * create (super1.c: the csum clamp then the dcl chunk clamp), so the tail
 * holds csum-region + chunk in total.  conf->dcl is set in setup_conf before
 * any region I/O (pages fault on demand; writeback runs at stop). */
static bool raidkm_csum_region(struct r5conf *conf, struct md_rdev *rdev,
			       sector_t *start, sector_t *sectors)
{
	sector_t region = rdev->data_offset + raidkm_tail_start(conf);
	sector_t dev = bdev_nr_sectors(rdev->bdev);

	if (dev <= region)
		return false;
	*start = region;
	*sectors = dev - region;
	/* with the row map the region has a fixed size, and the row map
	 * (then the snapshot metadata) follows it: never past it */
	if (conf->mddev->new_layout & RAIDKM_LAYOUT_ROWMAP)
		*sectors = min_t(sector_t, *sectors,
				 raidkm_csum_reserve_sectors(conf->mddev->dev_sectors));
	return true;
}

/* For rk_rowmap: where the CRC region starts on every member, in sectors
 * from its data_offset, or -1 when the CRCs have no region (in-core only,
 * or a member without room for it). */
s64 raidkm_csum_region_start(struct r5conf *conf)
{
	struct md_rdev *rdev;
	sector_t start, sectors;

	if (!conf->csum_disk)
		return -1;
	rdev_for_each(rdev, conf->mddev) {
		/* the members in the array; a spare gets its region when
		 * it is added (raidkm_rowmap_init() skips spares too) */
		if (rdev->raid_disk < 0 || test_bit(Faulty, &rdev->flags) ||
		    test_bit(Journal, &rdev->flags) || !rdev->bdev)
			continue;
		if (!raidkm_csum_region(conf, rdev, &start, &sectors))
			return -1;
	}
	return raidkm_tail_start(conf);
}

/* Load persisted CRCs from every member's region into the in-core xarray on
 * assemble.  Zero on-disk slots (never-written blocks) are left absent. */
/* --- addressing within a member's region ------------------------------ */
static unsigned long raidkm_csum_blkidx(struct r5conf *conf, sector_t sector)
{
	return sector >> RAID5_STRIPE_SHIFT(conf);
}
static unsigned long raidkm_csum_key(int member, unsigned long blk)
{
	return ((unsigned long)member << 40) | (blk / RAIDKM_CSUM_PER_PAGE);
}
static unsigned int raidkm_csum_slot(unsigned long blk)
{
	return blk % RAIDKM_CSUM_PER_PAGE;
}
/* pending-store key: per-BLOCK (page key above is per region page) */
static unsigned long raidkm_csum_pkey(int member, unsigned long blk)
{
	return ((unsigned long)member << 40) | blk;
}

/* Route a block's region page to its shard (page_index % nr_shards).  Every block
 * of a stripe shares one block-index -> one page_index -> the SAME shard, so a
 * stripe's whole verify and every store for its blocks land on one shard. */
static struct raidkm_csum_shard *raidkm_csum_shard_for(struct raidkm_csum_cache *c,
						       unsigned long blk)
{
	return &c->shards[(blk / RAIDKM_CSUM_PER_PAGE) % c->nr_shards];
}

/* --- region page I/O (BLOCKING; workqueue context only) ---------------- */

/* Member @m's device for region I/O, pinned (rdev_dec_pending when done), or
 * NULL if it has none that works.  raid5_remove_disk() frees an rdev whose
 * nr_pending stayed 0 over its grace period, so it is pinned under RCU.  When
 * a replacement takes over, remove_disk clears disks[m].rdev, then moves the
 * replacement there, then clears disks[m].replacement: a reader may see the
 * slot empty in between.  An epoch's pass runs beside that (and writes the
 * array clean after it), so it takes the replacement then -- the member the
 * slot is getting -- and reads rdev again after a replacement read empty. */
static struct md_rdev *raidkm_csum_rdev_get(struct r5conf *conf, int m)
{
	struct disk_info *p = &conf->disks[m];
	struct md_rdev *rdev;

	rcu_read_lock();
	rdev = READ_ONCE(p->rdev);
	if (!rdev) {
		smp_rmb();
		rdev = READ_ONCE(p->replacement);
		if (!rdev) {
			smp_rmb();
			rdev = READ_ONCE(p->rdev);
		}
	}
	if (rdev && !test_bit(Faulty, &rdev->flags))
		atomic_inc(&rdev->nr_pending);
	else
		rdev = NULL;
	rcu_read_unlock();
	return rdev;
}

static bool raidkm_csum_page_read(struct r5conf *conf, int m,
				  unsigned long pgidx, struct page *page)
{
	struct md_rdev *rdev = raidkm_csum_rdev_get(conf, m);
	sector_t rstart, rsec, off = pgidx * (PAGE_SIZE >> 9);
	bool ok;

	if (!rdev)
		return false;
	if (!raidkm_csum_region(conf, rdev, &rstart, &rsec) ||
	    off + (PAGE_SIZE >> 9) > rsec) {		/* past region end */
		rdev_dec_pending(rdev, conf->mddev);
		return false;
	}
	ok = sync_page_io(rdev, (rstart - rdev->data_offset) + off,
			  PAGE_SIZE, page, REQ_OP_READ, false);
	rdev_dec_pending(rdev, conf->mddev);
	return ok;
}

/* Snapshot region page @pg into @dst for a write-back: DIRTY is cleared
 * under pg->slock first (a store racing the write re-sets it, and its slot
 * lands in the next write-back), then the trailer (generation, self-CRC)
 * is filled in.  Caller holds the page's shard lock. */
static void raidkm_csum_snapshot(struct r5conf *conf,
				 struct raidkm_csum_page *pg, struct page *dst)
{
	void *crcs = page_address(dst);
	struct raidkm_csum_trailer *tr = crcs + RAIDKM_CSUM_BODY;
	u32 g;

	spin_lock(&pg->slock);
	clear_bit(RAIDKM_CSUM_P_DIRTY, &pg->flags);
	memcpy(crcs, page_address(pg->page), RAIDKM_CSUM_BODY);
	spin_unlock(&pg->slock);
	g = conf->csum_gen + 1;
	if (!g)
		g = 1;
	conf->csum_gen = g;
	tr->gen = cpu_to_le32(g);
	tr->self_crc = cpu_to_le32(raidkm_crc32c(0, crcs, RAIDKM_CSUM_BODY));
}

/* Snapshot-and-write a dirty page to its region.  DIRTY is cleared under
 * pg->slock BEFORE the snapshot: a store racing this flush re-sets DIRTY and
 * its slot lands either in this snapshot or in the next flush -- never lost
 * (eviction re-checks DIRTY under slock and keeps a re-dirtied page).  The
 * snapshot (shard bounce page; caller holds s->lock) lets sync_page_io run
 * unlocked and gives the trailer a stable image to cover. */
static bool raidkm_csum_page_flush(struct raidkm_csum_shard *s,
				   struct raidkm_csum_page *pg)
{
	struct r5conf *conf = s->cache->conf;
	int m = pg->key >> 40;
	unsigned long pgidx = pg->key & ((1UL << 40) - 1);
	struct md_rdev *rdev = conf->csum_disk ? raidkm_csum_rdev_get(conf, m) :
						 NULL;
	sector_t rstart, rsec, off = pgidx * (PAGE_SIZE >> 9);
	bool ok;

	if (!rdev) {
		clear_bit(RAIDKM_CSUM_P_DIRTY, &pg->flags);
		return true;
	}
	if (!raidkm_csum_region(conf, rdev, &rstart, &rsec) ||
	    off + (PAGE_SIZE >> 9) > rsec) {		/* past region end */
		rdev_dec_pending(rdev, conf->mddev);
		clear_bit(RAIDKM_CSUM_P_DIRTY, &pg->flags);
		return true;
	}
	raidkm_csum_snapshot(conf, pg, s->bounce);
	/* PREFLUSH too: eviction writes region pages without a flush
	 * (raidkm_csum_evict_locked), and FUA alone does not order this
	 * write after them -- an older image of this very page, written
	 * back earlier and still in a volatile cache, could reach the media
	 * after it.  A discard's dropped CRCs (raidkm_csum_drop_rows_io,
	 * the PCLEAR landing) would come back over the trimmed blocks, in U
	 * rows that no resync re-derives (found by the power-cut harness,
	 * whose dm-log-writes logs a plain write only at the next flush). */
	ok = sync_page_io(rdev, (rstart - rdev->data_offset) + off, PAGE_SIZE,
			  s->bounce, REQ_OP_WRITE | REQ_PREFLUSH | REQ_FUA,
			  false);
	atomic64_inc(&s->cache->nr_wb);
	if (!ok) {
		/* the page's CRCs are not on this member: keep the page dirty
		 * and fail the member, as md does for any write it could not
		 * place -- left in, it would read back its old CRCs after a
		 * crash or the next assembly (no resync covers a clean stop) */
		raidkm_csum_redirty(s, pg);
		pr_warn_ratelimited("md/raid:%s: native csum page write failed disk %d\n",
				    mdname(conf->mddev), m);
		md_error(conf->mddev, rdev);
	}
	rdev_dec_pending(rdev, conf->mddev);
	return ok;
}

/* The device sector sync_page_io() sends a data_offset-relative @sector to:
 * the batched region writes below must land exactly where the region page
 * faults (sync_page_io) read them back. */
static sector_t raidkm_csum_io_sector(struct md_rdev *rdev, sector_t sector)
{
	struct mddev *mddev = rdev->mddev;

	if (mddev->reshape_position != MaxSector &&
	    (mddev->reshape_backwards == (sector >= mddev->reshape_position)))
		return sector + rdev->new_data_offset;
	return sector + rdev->data_offset;
}

static void raidkm_csum_wb_endio(struct bio *bio)
{
	struct raidkm_csum_wb *wb = bio->bi_private;

	if (atomic_dec_and_test(&wb->inflight))
		complete(&wb->done);
}

/* The shard's batch buffers (allocated with the cache), with the snapshot
 * pages a write-back batch needs: made on first use, an eighth of the
 * shard's ceiling (2 or more: a shard holds 16 pages or more; at most
 * RAIDKM_CSUM_WB_BATCH), the eviction round after a single fault, so a
 * small cache does not pin more for them than it holds.  The round after
 * a fault batch (up to a quarter of the ceiling over it) writes in two
 * or three rounds of that size.  NULL if there are none (callers fall back
 * to one synchronous I/O per page, and say so once).  @snaps: false for a
 * read batch, which needs none.  Caller holds s->lock. */
static struct raidkm_csum_wb *raidkm_csum_wb_get(struct raidkm_csum_shard *s,
						 bool snaps)
{
	struct raidkm_csum_wb *wb = s->wb;
	unsigned int want = clamp_t(unsigned int, s->max / 8, 2,
				    RAIDKM_CSUM_WB_BATCH);

	if (wb && snaps)
		while (wb->nsnap < want) {
			struct page *p = alloc_page(GFP_NOIO | __GFP_NOWARN);

			if (!p)
				break;
			wb->snap[wb->nsnap++] = p;
		}
	if (!wb || (snaps && !wb->nsnap)) {
		pr_warn_once("md/raid:%s: native csum: no memory for batched region I/O, one page at a time\n",
			     mdname(s->cache->conf->mddev));
		return NULL;
	}
	return wb;
}

static void raidkm_csum_wb_free(struct raidkm_csum_shard *s)
{
	unsigned int i;

	if (!s->wb)
		return;
	for (i = 0; i < s->wb->nsnap; i++)
		__free_page(s->wb->snap[i]);
	kvfree(s->wb);
	s->wb = NULL;
}

/* Write back the dirty pages among @pgs[0..n) (one shard's, caller holds
 * s->lock): each one snapshotted as raidkm_csum_page_flush() does (DIRTY
 * cleared under pg->slock first, so a racing store re-dirties it and lands
 * in the next write-back), all of them submitted at once under one plug,
 * and waited for.  No member cache flush: the pages may sit in volatile
 * caches until the next one (raidkm_csum_evict_locked says why that is
 * enough; raidkm_csum_writeback flushes every member at the end).  A page
 * whose write failed is left dirty and its member failed, as
 * raidkm_csum_page_flush() does.  Returns false if any page failed. */
static bool raidkm_csum_flush_batch(struct raidkm_csum_shard *s,
				    struct raidkm_csum_page **pgs,
				    unsigned int n)
{
	struct r5conf *conf = s->cache->conf;
	struct raidkm_csum_wb *wb = n > 1 ? raidkm_csum_wb_get(s, true) : NULL;
	unsigned int i, k, done = 0, ne;
	struct blk_plug plug;
	bool ok = true;

	if (!wb) {
		for (i = 0; i < n; i++)
			if (test_bit(RAIDKM_CSUM_P_DIRTY, &pgs[i]->flags) &&
			    !raidkm_csum_page_flush(s, pgs[i]))
				ok = false;
		return ok;
	}
	while (done < n) {
		ne = 0;
		atomic_set(&wb->inflight, 1);
		reinit_completion(&wb->done);
		blk_start_plug(&plug);
		for (; done < n && ne < wb->nsnap; done++) {
			struct raidkm_csum_page *pg = pgs[done];
			struct raidkm_csum_wb_ent *e = &wb->ent[ne];
			int m = pg->key >> 40;
			unsigned long pgidx = pg->key & ((1UL << 40) - 1);
			struct md_rdev *rdev;
			sector_t rstart, rsec, off = pgidx * (PAGE_SIZE >> 9);

			if (!test_bit(RAIDKM_CSUM_P_DIRTY, &pg->flags))
				continue;
			rdev = raidkm_csum_rdev_get(conf, m);
			if (!conf->csum_disk || !rdev) {
				/* nowhere to write it: as raidkm_csum_page_flush */
				if (rdev)
					rdev_dec_pending(rdev, conf->mddev);
				clear_bit(RAIDKM_CSUM_P_DIRTY, &pg->flags);
				continue;
			}
			if (!raidkm_csum_region(conf, rdev, &rstart, &rsec) ||
			    off + (PAGE_SIZE >> 9) > rsec) {
				rdev_dec_pending(rdev, conf->mddev);
				clear_bit(RAIDKM_CSUM_P_DIRTY, &pg->flags);
				continue;
			}
			raidkm_csum_snapshot(conf, pg, wb->snap[ne]);
			/* REQ_SYNC as sync_page_io: the worker waits on it
			 * holding the shard lock, so no write throttling */
			bio_init(&e->bio, rdev->bdev, &e->bvec, 1,
				 REQ_OP_WRITE | REQ_SYNC);
			e->bio.bi_iter.bi_sector = raidkm_csum_io_sector(rdev,
					(rstart - rdev->data_offset) + off);
			__bio_add_page(&e->bio, wb->snap[ne], PAGE_SIZE, 0);
			e->bio.bi_private = wb;
			e->bio.bi_end_io = raidkm_csum_wb_endio;
			e->pg = pg;
			e->rdev = rdev;
			ne++;
			atomic_inc(&wb->inflight);
			submit_bio(&e->bio);
			atomic64_inc(&s->cache->nr_wb);
		}
		blk_finish_plug(&plug);
		if (!atomic_dec_and_test(&wb->inflight))
			wait_for_completion_io(&wb->done);
		/* a member a write failed on is failed, and its pages stay
		 * dirty */
		for (i = 0; i < ne; i++) {
			struct md_rdev *rdev = wb->ent[i].rdev;
			bool bad = false;

			if (!rdev)
				continue;		/* member done below */
			for (k = i; k < ne; k++)
				if (wb->ent[k].rdev == rdev &&
				    wb->ent[k].bio.bi_status)
					bad = true;
			if (bad) {
				pr_warn_ratelimited("md/raid:%s: native csum page write failed %pg\n",
						    mdname(conf->mddev), rdev->bdev);
				md_error(conf->mddev, rdev);
				ok = false;
			}
			for (k = i; k < ne; k++) {
				if (wb->ent[k].rdev != rdev)
					continue;
				if (bad)
					raidkm_csum_redirty(s, wb->ent[k].pg);
				bio_uninit(&wb->ent[k].bio);
				wb->ent[k].rdev = NULL;
				rdev_dec_pending(rdev, conf->mddev);
			}
		}
	}
	return ok;
}

static void raidkm_csum_page_free(struct raidkm_csum_page *pg)
{
	__free_page(pg->page);
	kfree(pg);
}

/* Eviction path: lock-free readers (raidkm_csum_peek) may still hold the page
 * inside an RCU section after xa_erase, so free after a grace period. */
static void raidkm_csum_page_free_rcu(struct rcu_head *head)
{
	raidkm_csum_page_free(container_of(head, struct raidkm_csum_page, rcu));
}

/* --- slot access within a resident page -------------------------------- */
static bool raidkm_csum_get_slot(struct raidkm_csum_page *pg,
				 unsigned long blk, u32 *crc)
{
	__le32 *crcs;
	u32 c;

	if (test_bit(RAIDKM_CSUM_P_REBUILD, &pg->flags))
		return false;
	crcs = kmap_local_page(pg->page);
	c = le32_to_cpu(crcs[raidkm_csum_slot(blk)]);
	kunmap_local(crcs);
	if (!c)
		return false;				/* never written */
	*crc = (c == RAIDKM_CSUM_ZERO_MARK) ? 0 : c;
	return true;
}

/* Mark resident page @pg of shard @s dirty, under pg->slock.  An epoch's
 * pass (raidkm_csum_writeback) finds the pages to write by the xarray mark
 * RAIDKM_CSUM_XA_DIRTY instead of walking every resident page (a full-
 * coverage cache of a big array holds millions).  The mark is set on DIRTY's
 * 0 -> 1 edge, before the store's epoch note (its barrier orders the mark
 * before the epoch test, as it does the slot).  Every 0 -> 1 edge is made
 * here, under pg->slock, so a second setter that finds the bit set finds the
 * mark set too.  The bit is cleared elsewhere (a write-back, with or without
 * the slock) and the mark may outlive it: raidkm_csum_unmark_clean() drops
 * it with the bit re-tested under the xa lock, and a store that sets the bit
 * after that test sets the mark after the lock is released.  So a DIRTY page
 * is always marked.  (A store takes the xa lock once per page per epoch.) */
static void raidkm_csum_dirty(struct raidkm_csum_shard *s,
			      struct raidkm_csum_page *pg)
{
	lockdep_assert_held(&pg->slock);
	if (!test_and_set_bit(RAIDKM_CSUM_P_DIRTY, &pg->flags))
		xa_set_mark(&s->pages, pg->key, RAIDKM_CSUM_XA_DIRTY);
}

/* A write-back of @pg failed: dirty again (its CRCs are not on the member) */
static void raidkm_csum_redirty(struct raidkm_csum_shard *s,
				struct raidkm_csum_page *pg)
{
	spin_lock(&pg->slock);
	raidkm_csum_dirty(s, pg);
	spin_unlock(&pg->slock);
}

/* Drop the dirty marks of the clean pages among @pgs (shard lock held, so
 * they are resident), under one xa lock. */
static void raidkm_csum_unmark_clean(struct raidkm_csum_shard *s,
				     struct raidkm_csum_page **pgs,
				     unsigned int n)
{
	unsigned int i;

	xa_lock(&s->pages);
	for (i = 0; i < n; i++)
		if (!test_bit(RAIDKM_CSUM_P_DIRTY, &pgs[i]->flags))
			__xa_clear_mark(&s->pages, pgs[i]->key,
					RAIDKM_CSUM_XA_DIRTY);
	xa_unlock(&s->pages);
}

/* A NEW CRC set here must be pinned and noted (raidkm_csum_epoch_pin,
 * raidkm_csum_epoch_note), as raidkm_csum_store() does, or, for a resync's
 * re-derive, held against md's checkpoint (raidkm_csum_sync_note, as in
 * raidkm_csum_verify_stripe()): otherwise md may mark the array clean, or
 * record a resync checkpoint past it, with it in the cache only (plan A).  Landing a parked store needs neither: it
 * was noted when it parked. */
static void raidkm_csum_set_slot(struct raidkm_csum_shard *s,
				 struct raidkm_csum_page *pg,
				 unsigned long blk, u32 crc)
{
	__le32 *crcs = kmap_local_page(pg->page);

	crcs[raidkm_csum_slot(blk)] =
		cpu_to_le32(crc ? crc : RAIDKM_CSUM_ZERO_MARK);
	kunmap_local(crcs);
	clear_bit(RAIDKM_CSUM_P_REBUILD, &pg->flags);
	raidkm_csum_dirty(s, pg);
}

/* --- the cache (per-shard mutex-guarded; workqueue-only) --------------- */
/* Over the ceiling: evict the coldest pages down to a low watermark (an
 * eighth of the ceiling below it, at most a write-back batch), writing the
 * dirty ones back first in one batch so they become evictable.  Evicting a
 * batch at a time spreads one batched write-back over the next faults
 * instead of paying a synchronous write per fault.  The page at the LRU
 * head (the one just faulted in) is never evicted.  Caller holds s->lock.
 *
 * The write-back does not flush the members' caches: a page read back
 * after its write completed reads the new image whatever the cache, and
 * stable media matter only across a power loss.  The page was dirtied in an
 * epoch that holds the array dirty (raidkm_csum_epoch_note) until its pass,
 * which ends with a cache flush of every member (raidkm_csum_writeback),
 * issued after this write completed (both run under the shard lock): md
 * marks the array clean only after that flush, and a crash before it
 * resyncs and re-derives these CRCs.  A clean stop does the same.  The CRC drops
 * of discarded rows must reach stable media before the trim and are never
 * re-derived (a resync skips U rows): they write with PREFLUSH|FUA
 * (raidkm_csum_page_flush), so no older image of the page written here
 * can land after them, or zero whole pages and then flush. */
static void raidkm_csum_evict_locked(struct raidkm_csum_shard *s)
{
	struct raidkm_csum_page *pg, *head, *cand[RAIDKM_CSUM_WB_BATCH];
	unsigned int low, want, n = 0, i;

	if (s->nr <= s->max)
		return;
	low = s->max - min_t(unsigned int, s->max / 8, RAIDKM_CSUM_WB_BATCH - 1);
	want = min_t(unsigned int, s->nr - low, RAIDKM_CSUM_WB_BATCH);
	head = list_first_entry(&s->lru, struct raidkm_csum_page, lru);
	list_for_each_entry_reverse(pg, &s->lru, lru) {
		if (n == want || pg == head)
			break;
		cand[n++] = pg;
	}
	raidkm_csum_flush_batch(s, cand, n);
	for (i = 0; i < n; i++) {
		pg = cand[i];
		/* A store may have re-dirtied the page while the write-back
		 * ran unlocked; keep such a page resident (the next pass
		 * writes it) so its slot is never lost.  The erase runs
		 * under pg->slock so a concurrent store either saw the page
		 * resident (its slot is covered by the DIRTY re-check here)
		 * or falls back to the pending xarray. */
		spin_lock(&pg->slock);
		if (test_bit(RAIDKM_CSUM_P_DIRTY, &pg->flags)) {
			spin_unlock(&pg->slock);
			continue;
		}
		xa_erase(&s->pages, pg->key);
		spin_unlock(&pg->slock);
		list_del(&pg->lru);
		s->nr--;
		atomic64_inc(&s->cache->nr_evict);
		call_rcu(&pg->rcu, raidkm_csum_page_free_rcu);
	}
}

/* Clear, in the page image @crcs of region page @key, the slots of the
 * blocks a raidkm_csum_drop_rows() in progress drops: the disk may still
 * hold their old CRCs.  Caller holds the page's shard lock (the drop sets
 * the range before it takes any shard lock, clears it after its writes). */
static void raidkm_csum_drop_range_locked(struct raidkm_csum_cache *c,
					  unsigned long key, __le32 *crcs)
{
	unsigned long p0 = (key & ((1UL << 40) - 1)) * RAIDKM_CSUM_PER_PAGE;
	unsigned long b0, b1, lo, hi;

	spin_lock(&c->drop_lock);
	b0 = c->drop_b0;
	b1 = c->drop_b1;
	spin_unlock(&c->drop_lock);
	lo = max(b0, p0);
	hi = min(b1, p0 + RAIDKM_CSUM_PER_PAGE);
	if (lo < hi)
		memset(&crcs[lo - p0], 0, (hi - lo) * sizeof(*crcs));
}

/* The drop sequence (raidkm_csum_cache.drop_seq), read before a region
 * page read is issued and again after it completed: different means a
 * drop ran to its end meanwhile -- the read may have taken the page before
 * the drop zeroed it on disk, and the drop's range is gone, so installing
 * it would bring dropped CRCs back.  (A drop still running when the page
 * is installed clears its range itself: raidkm_csum_drop_range_locked.) */
static unsigned int raidkm_csum_drop_seq(struct raidkm_csum_cache *c)
{
	unsigned int seq;

	spin_lock(&c->drop_lock);
	seq = c->drop_seq;
	spin_unlock(&c->drop_lock);
	return seq;
}

static struct raidkm_csum_page *raidkm_csum_page_alloc(unsigned long key)
{
	struct raidkm_csum_page *pg = kzalloc(sizeof(*pg), GFP_NOIO);

	if (!pg)
		return NULL;
	pg->page = alloc_page(GFP_NOIO);
	if (!pg->page) {
		kfree(pg);
		return NULL;
	}
	pg->key = key;
	spin_lock_init(&pg->slock);
	return pg;
}

/* Publish region page @pg, its image just read from disk (@read_ok) or, with
 * no on-disk region, to be zeroed; NULL (and @pg freed) if it cannot be.
 * Does not evict.  Caller holds s->lock. */
static struct raidkm_csum_page *raidkm_csum_install(struct raidkm_csum_shard *s,
						    struct raidkm_csum_page *pg,
						    bool read_ok)
{
	struct r5conf *conf = s->cache->conf;
	unsigned long key = pg->key;

	if (conf->csum_disk) {
		void *crcs = page_address(pg->page);
		struct raidkm_csum_trailer *tr = crcs + RAIDKM_CSUM_BODY;

		if (!read_ok) {
			/* Transient region-I/O failure: do NOT publish a clean
			 * zero page -- it would silently shadow the real
			 * on-region tags, and once a store dirtied it, the
			 * flush would write zeros over up to 1021 good CRCs.
			 * Fail the lookup (verify/store skip this time); the
			 * next fault retries. */
			raidkm_csum_page_free(pg);
			return NULL;
		}
		if (le32_to_cpu(tr->gen) == 0) {
			clear_page(crcs);			/* never written */
		} else if (le32_to_cpu(tr->self_crc) !=
			   raidkm_crc32c(0, crcs, RAIDKM_CSUM_BODY)) {
			pr_warn_ratelimited("md/raid:%s: native csum region page rotted (disk %lu page %lu); slots absent, will re-derive\n",
				mdname(conf->mddev), key >> 40,
				key & ((1UL << 40) - 1));
			clear_page(crcs);
			set_bit(RAIDKM_CSUM_P_REBUILD, &pg->flags);
		}
		raidkm_csum_drop_range_locked(s->cache, key, crcs);
	} else {
		clear_page(page_address(pg->page));	/* in-core only */
	}
	if (xa_err(xa_store(&s->pages, key, pg, GFP_NOIO))) {
		raidkm_csum_page_free(pg);
		return NULL;
	}
	list_add(&pg->lru, &s->lru);
	s->nr++;
	return pg;
}

/* Return the resident region page for `key`, faulting it in on a miss.  NULL on
 * OOM (caller skips verify/store).  BLOCKING; caller holds s->lock. */
static struct raidkm_csum_page *raidkm_csum_get(struct raidkm_csum_shard *s,
						unsigned long key)
{
	struct r5conf *conf = s->cache->conf;
	struct raidkm_csum_page *pg;
	bool ok = true;

	pg = xa_load(&s->pages, key);
	if (pg) {
		list_move(&pg->lru, &s->lru);
		return pg;
	}
	pg = raidkm_csum_page_alloc(key);
	if (!pg)
		return NULL;
	if (conf->csum_disk) {
		unsigned int seq, tries = 0;

		do {
			seq = raidkm_csum_drop_seq(s->cache);
			ok = raidkm_csum_page_read(conf, key >> 40,
						   key & ((1UL << 40) - 1),
						   pg->page);
			atomic64_inc(&s->cache->nr_fault);
		} while (ok && raidkm_csum_drop_seq(s->cache) != seq &&
			 ++tries < 16);
		if (tries == 16)
			ok = false;	/* drops back to back: fail the lookup */
	}
	pg = raidkm_csum_install(s, pg, ok);
	if (pg)
		raidkm_csum_evict_locked(s);
	return pg;
}

/* Fault in, with reads in parallel, those of the region pages @keys[0..n)
 * (distinct, one shard's) that are not resident, then one eviction round.
 * At most a quarter of the ceiling is read, so that round cannot evict
 * what it just read; the rest fault one at a time (or in the next batch:
 * the shard worker batches a group of queued stripes, and each stripe's
 * verify then batches what the group missed).  One miss is not batched.
 * Used for a write stripe's verify (raidkm_csum_verify_stripe): its blocks' CRCs sit
 * in one page index of every member, and faulting those pages one
 * synchronous read at a time (the reads' members first, then the written
 * ones' as their stores landed) was what a cache smaller than the region
 * spent its time on.  Caller holds s->lock. */
#define RAIDKM_CSUM_RA_BATCH	32
#define RAIDKM_CSUM_VBATCH	8	/* stripes verified per fault batch */

static bool csum_test_no_group_fault;	/* testing only: one read per fault */
module_param(csum_test_no_group_fault, bool, 0644);
MODULE_PARM_DESC(csum_test_no_group_fault,
		 "TESTING ONLY: fault a write stripe's native-csum region pages one synchronous read at a time");

static void raidkm_csum_fault_batch(struct raidkm_csum_shard *s,
				    const unsigned long *keys, unsigned int n)
{
	struct r5conf *conf = s->cache->conf;
	struct raidkm_csum_page *pgs[RAIDKM_CSUM_RA_BATCH];
	unsigned long miss[RAIDKM_CSUM_RA_BATCH];
	unsigned int np = 0, i, lim, seq;
	struct raidkm_csum_wb *wb;
	struct blk_plug plug;
	bool stale;

	if (!conf->csum_disk)
		return;
	lim = min_t(unsigned int, RAIDKM_CSUM_RA_BATCH, s->max / 4);
	/* the misses first, allocated only if there are two or more: a
	 * stripe after the worker's group batch usually misses none or one,
	 * which faults on its own */
	for (i = 0; i < n && np < lim; i++) {
		struct raidkm_csum_page *r = xa_load(&s->pages, keys[i]);

		if (r) {
			/* in use: keep it out of this round's eviction */
			list_move(&r->lru, &s->lru);
			continue;
		}
		miss[np++] = keys[i];
	}
	if (np < 2)
		return;
	for (i = 0; i < np; i++) {
		pgs[i] = raidkm_csum_page_alloc(miss[i]);
		if (!pgs[i])
			break;
	}
	np = i;
	wb = np > 1 ? raidkm_csum_wb_get(s, false) : NULL;
	if (!wb) {
		/* one page (or no buffers): it faults on its own */
		for (i = 0; i < np; i++)
			raidkm_csum_page_free(pgs[i]);
		return;
	}
	seq = raidkm_csum_drop_seq(s->cache);
	atomic_set(&wb->inflight, 1);
	reinit_completion(&wb->done);
	blk_start_plug(&plug);
	for (i = 0; i < np; i++) {
		struct raidkm_csum_wb_ent *we = &wb->ent[i];
		struct raidkm_csum_page *pg = pgs[i];
		int m = pg->key >> 40;
		unsigned long pgidx = pg->key & ((1UL << 40) - 1);
		struct md_rdev *rdev = raidkm_csum_rdev_get(conf, m);
		sector_t rstart, rsec, off = pgidx * (PAGE_SIZE >> 9);

		we->pg = pg;
		we->rdev = NULL;
		if (!rdev)
			continue;
		if (!raidkm_csum_region(conf, rdev, &rstart, &rsec) ||
		    off + (PAGE_SIZE >> 9) > rsec) {
			rdev_dec_pending(rdev, conf->mddev);
			continue;
		}
		we->rdev = rdev;
		bio_init(&we->bio, rdev->bdev, &we->bvec, 1, REQ_OP_READ);
		we->bio.bi_iter.bi_sector = raidkm_csum_io_sector(rdev,
				(rstart - rdev->data_offset) + off);
		__bio_add_page(&we->bio, pg->page, PAGE_SIZE, 0);
		we->bio.bi_private = wb;
		we->bio.bi_end_io = raidkm_csum_wb_endio;
		atomic_inc(&wb->inflight);
		submit_bio(&we->bio);
		atomic64_inc(&s->cache->nr_fault);
	}
	blk_finish_plug(&plug);
	if (!atomic_dec_and_test(&wb->inflight))
		wait_for_completion_io(&wb->done);
	/* a drop ended meanwhile: install none (they fault on their own) */
	stale = raidkm_csum_drop_seq(s->cache) != seq;
	for (i = 0; i < np; i++) {
		struct raidkm_csum_wb_ent *we = &wb->ent[i];
		bool ok = false;

		if (we->rdev) {
			ok = !we->bio.bi_status;
			bio_uninit(&we->bio);
			rdev_dec_pending(we->rdev, conf->mddev);
			we->rdev = NULL;
		}
		if (ok && !stale)
			raidkm_csum_install(s, we->pg, true);
		else
			raidkm_csum_page_free(we->pg);	/* faults on its own */
	}
	raidkm_csum_evict_locked(s);
}

/* Lock-free, non-blocking expected-CRC lookup for the inline (completion
 * context) verify.  Returns 1 = *want valid; 0 = no stored CRC (never-written
 * or rotted -> skip verify, always safe); -1 = cannot answer without blocking
 * (region page not resident) -> caller defers to the shard worker. */
static int raidkm_csum_peek(struct r5conf *conf, int member, unsigned long blk,
			    u32 *want)
{
	struct raidkm_csum_shard *s = raidkm_csum_shard_for(conf->csum, blk);
	struct raidkm_csum_page *pg;
	void *e;
	int ret = -1;
	u32 c;

	e = xa_load(&s->pending, raidkm_csum_pkey(member, blk));
	if (e == RAIDKM_CSUM_PCLEAR)
		return 0;			/* being discarded: no CRC */
	if (e) {
		*want = (u32)xa_to_value(e);
		return 1;
	}
	/* pending-then-slot order pairs with the worker's slot-store-before-
	 * pending-erase, so a parked store is never invisible to a reader.
	 * (A stale slot read that slips through is a MISMATCH, and every
	 * mismatch is recheck-verified before it is trusted.) */
	smp_rmb();
	rcu_read_lock();
	pg = xa_load(&s->pages, raidkm_csum_key(member, blk));
	if (pg && !test_bit(RAIDKM_CSUM_P_REBUILD, &pg->flags)) {
		__le32 *crcs = page_address(pg->page);

		c = le32_to_cpu(READ_ONCE(crcs[raidkm_csum_slot(blk)]));
		if (!c) {
			ret = 0;			/* never written */
		} else {
			*want = (c == RAIDKM_CSUM_ZERO_MARK) ? 0 : c;
			ret = 1;
		}
	}
	rcu_read_unlock();
	return ret;
}

/* Blocking expected-CRC lookup: pending store first (authoritative until the
 * worker lands it), then the region page, faulting it in.  Caller holds
 * s->lock.  False = no stored CRC (never written / rotted / OOM) -> skip. */
static bool raidkm_csum_expected(struct raidkm_csum_shard *s, int member,
				 unsigned long blk, u32 *want)
{
	void *e = xa_load(&s->pending, raidkm_csum_pkey(member, blk));
	struct raidkm_csum_page *pg;

	if (e == RAIDKM_CSUM_PCLEAR)
		return false;			/* being discarded: no CRC */
	if (e) {
		*want = (u32)xa_to_value(e);
		return true;
	}
	pg = raidkm_csum_get(s, raidkm_csum_key(member, blk));
	if (!pg)
		return false;
	return raidkm_csum_get_slot(pg, blk, want);
}

/*
 * A write racing a member discard of the same blocks.  make_discard_request()
 * drops the CRCs of the rows it trims (raidkm_csum_drop_rows()) and only then
 * attaches the discard to their stripes, one at a time.  A write that is
 * issued in between stores its CRC after the drop; the trim then zeroes the
 * block under it, and the block fails its CRC on every read (found 11-04:
 * 4K random writes and one-row trims of the same rows; with m stale blocks in
 * a stripe nothing repairs it).
 *
 * So the discard registers [cur, end), the blocks it has dropped and not yet
 * attached, before the drop, and moves cur up as it attaches its stripes.  A
 * CRC stored for a block in such a range leaves the slot empty instead: the
 * write that stores it was issued before the discard reached its stripe,
 * and the discard waits for it to complete (towrite, written, the row write
 * lock) before it attaches, so the block is trimmed after it.  Empty only
 * skips verify (the safe direction), and a crash before the trim leaves the
 * write's data unverified, never a stale CRC.  A write issued after the
 * discard attached waits for it (R5_Overlap) and stores its CRC normally.
 *
 * Declustered, ngroups stripes share a sector and the discard may sleep
 * between them (a write in flight on the next group), so cur moves only
 * once all are attached; `att` names the members whose stripe at cur is
 * attached already, which a store then treats as past the range.  cur and
 * att change together under `seq`.
 *
 * Ordering with the drop: the range is registered (and nr_disc raised)
 * before the drop starts.  The drop clears resident slots under pg->slock
 * and parked stores under s->lock; a store tests the range under pg->slock
 * (resident) or after it parked and before it queues the worker (smp_mb),
 * so it either sees the range or is cleared by the drop.
 *
 * A store that sees the range parks RAIDKM_CSUM_PCLEAR for the block, over
 * whatever it parked: the shard worker may have landed that CRC meanwhile
 * (queued for another entry), and even written the page back.  The worker
 * lands PCLEAR as an empty slot and writes the page if it is dirty; the
 * discard attaches no stripe while any PCLEAR is parked (nr_clear), so the
 * empty slot is on disk before the trim.  The store itself never sleeps on
 * region I/O: it runs in ops_run_io and, for the row layer, in submit_bio.
 *
 * The ranges are an RCU list: the store tests them on every CRC while any
 * discard runs, so it takes no lock.
 */
struct raidkm_csum_disc {
	struct list_head	l;
	struct rcu_head		rcu;
	seqlock_t		seq;		/* cur and att */
	unsigned long		cur, end;	/* blocks, per member */
	unsigned int		ndisks;
	unsigned long		att[];		/* members attached at cur */
};

/* testing only: the old order (the store ignores the discard's range) */
static bool csum_test_discard_race;
module_param(csum_test_discard_race, bool, 0644);
MODULE_PARM_DESC(csum_test_discard_race,
		 "TESTING ONLY: let a write racing a member discard store the CRC the trim then makes stale");

static bool raidkm_csum_in_discard(struct raidkm_csum_cache *c, int member,
				   unsigned long blk)
{
	struct raidkm_csum_disc *d;
	bool hit = false;
	unsigned int sq;

	if (!atomic_read(&c->nr_disc))
		return false;
	rcu_read_lock();
	list_for_each_entry_rcu(d, &c->disc, l) {
		if (blk >= d->end)
			continue;
		do {
			unsigned long cur;

			sq = read_seqbegin(&d->seq);
			cur = d->cur;
			hit = blk > cur ||
			      (blk == cur && !test_bit(member, d->att));
		} while (read_seqretry(&d->seq, sq));
		if (hit)
			break;
	}
	rcu_read_unlock();
	return hit;
}

/* NULL: no memory, the caller sends no discard down (a hint) */
static struct raidkm_csum_disc *raidkm_csum_disc_add(struct r5conf *conf,
						     unsigned long b0,
						     unsigned long b1)
{
	struct raidkm_csum_cache *c = conf->csum;
	struct raidkm_csum_disc *d;

	d = kzalloc(struct_size(d, att, BITS_TO_LONGS(conf->raid_disks)),
		    GFP_NOIO);
	if (!d)
		return NULL;
	seqlock_init(&d->seq);
	d->cur = b0;
	d->end = b1;
	d->ndisks = conf->raid_disks;
	spin_lock_irq(&c->disc_lock);
	list_add_rcu(&d->l, &c->disc);
	atomic_inc(&c->nr_disc);
	spin_unlock_irq(&c->disc_lock);
	smp_mb();	/* the range before the drop's scans; pairs with the
			 * park-then-test in raidkm_csum_store() */
	return d;
}

/* the discard is attached to @sh, at d->cur: its members are past the range */
static void raidkm_csum_disc_attached(struct r5conf *conf,
				      struct raidkm_csum_disc *d,
				      struct stripe_head *sh)
{
	int i;

	write_seqlock(&d->seq);
	for (i = 0; i < sh->disks; i++)
		__set_bit(raidkm_sh_pdisk_rw(conf, sh, i, true), d->att);
	write_sequnlock(&d->seq);
}

/* every stripe at d->cur is attached: on to @next */
static void raidkm_csum_disc_advance(struct raidkm_csum_disc *d,
				     unsigned long next)
{
	write_seqlock(&d->seq);
	d->cur = next;
	bitmap_zero(d->att, d->ndisks);
	write_sequnlock(&d->seq);
}

static void raidkm_csum_disc_del(struct raidkm_csum_cache *c,
				 struct raidkm_csum_disc *d)
{
	spin_lock_irq(&c->disc_lock);
	list_del_rcu(&d->l);
	atomic_dec(&c->nr_disc);
	spin_unlock_irq(&c->disc_lock);
	kfree_rcu(d, rcu);
}

/* a parked PCLEAR left `pending` (landed, superseded or dropped) */
static void raidkm_csum_clear_done(struct raidkm_csum_cache *c)
{
	if (atomic_dec_and_test(&c->nr_clear))
		wake_up_all(&c->clear_wq);
}

/* a discard is about to attach a stripe: the PCLEARs parked so far are on
 * disk first.  Sleeps (on the shard workers, which do the region I/O in
 * their own context, so it is safe in submit_bio). */
static void raidkm_csum_wait_clears(struct raidkm_csum_cache *c)
{
	if (c && atomic_read(&c->nr_clear))
		wait_event(c->clear_wq, !atomic_read(&c->nr_clear));
}

/* empty the slot of @blk in resident page @pg (pg->slock held); true when
 * it held a CRC (the page is then dirty) */
static bool raidkm_csum_clear_slot_locked(struct raidkm_csum_shard *s,
					  struct raidkm_csum_page *pg,
					  unsigned long blk)
{
	__le32 *crcs = kmap_local_page(pg->page);
	bool had = crcs[raidkm_csum_slot(blk)] != 0;

	crcs[raidkm_csum_slot(blk)] = 0;
	kunmap_local(crcs);
	if (had)
		raidkm_csum_dirty(s, pg);
	return had;
}

/*
 * The CRC of @blk on @member is about to be trimmed: park PCLEAR over any
 * parked store, for the worker to land as an empty slot, on disk before the
 * discard attaches (see raidkm_csum_disc).  Never sleeps on region I/O.  A
 * failed insert (no memory) erases the parked store instead, which leaves
 * only a CRC the worker landed already and wrote back in the few
 * instructions since: warned about.
 */
static void raidkm_csum_park_clear(struct raidkm_csum_cache *c,
				   struct raidkm_csum_shard *s,
				   unsigned long pk)
{
	void *old = xa_store(&s->pending, pk, RAIDKM_CSUM_PCLEAR, GFP_NOIO);

	if (xa_is_err(old)) {
		old = xa_erase(&s->pending, pk);
		if (old) {
			atomic_dec(&s->pending_nr);
			if (old == RAIDKM_CSUM_PCLEAR)
				raidkm_csum_clear_done(c);
			wake_up(&s->pending_waitq);
		}
		pr_warn_ratelimited("md/raid:%s: native csum: no memory to clear the CRC of a block being discarded\n",
				    mdname(c->conf->mddev));
		return;
	}
	if (!old)
		atomic_inc(&s->pending_nr);
	if (old != RAIDKM_CSUM_PCLEAR)
		atomic_inc(&c->nr_clear);
	queue_work(c->wq, &s->work);
}

/* Called from ops_run_io (write issue; stripe path, must not block on region
 * I/O).  Fast path: the region page is resident -> write the slot right here
 * under pg->slock (a few ns, no fault).  The in-core cache is then
 * authoritative IMMEDIATELY, which is what lets reads verify inline with no
 * ordering dependence on the worker.  Miss: park the CRC in the shard's
 * pending xarray (checked first by every verify path) for the worker to land.
 * An xa_store failure drops the store -- the absent-slot re-derive backstop
 * keeps that safe, exactly as the old dropped-kzalloc path did. */
static void raidkm_csum_store_one(struct r5conf *conf, int member,
				  unsigned long blk, u32 crc)
{
	struct raidkm_csum_cache *c = conf->csum;
	struct raidkm_csum_shard *s = raidkm_csum_shard_for(c, blk);
	unsigned long pk = raidkm_csum_pkey(member, blk);
	struct raidkm_csum_page *pg;
	void *e;

	/* A parked store for this blk still pending?  SUPERSEDE IT IN PLACE,
	 * never the slot: the worker may otherwise land the old parked value
	 * over our newer direct slot write (a first-write flood parks
	 * millions of stores; a rewrite arriving while that backlog drains
	 * hit exactly this).  The worker's cmpxchg-erase fails on a
	 * superseded entry and a later pass lands the new value; until then
	 * `pending` shadows the slot for every verify path.  cmpxchg on an
	 * existing entry does not allocate, so it cannot fail; if the worker
	 * landed + erased the entry between the load and the cmpxchg, fall
	 * through to the normal paths (the landing is complete, so a direct
	 * slot write can no longer be overtaken). */
	/* the discard guard (raidkm_csum_disc); off only for the negative
	 * control */
	bool guard = !csum_test_discard_race;

	e = xa_load(&s->pending, pk);
	if (e) {
		if (xa_cmpxchg(&s->pending, pk, e, xa_mk_value(crc),
			       GFP_NOWAIT) == e) {
			if (e == RAIDKM_CSUM_PCLEAR)
				raidkm_csum_clear_done(c);
			goto parked;
		}
	}
	rcu_read_lock();
	pg = xa_load(&s->pages, raidkm_csum_key(member, blk));
	if (pg) {
		spin_lock(&pg->slock);
		/* still resident? (eviction erases under slock) */
		if (xa_load(&s->pages, raidkm_csum_key(member, blk)) == pg) {
			/* a discard about to trim the block: leave it empty
			 * (raidkm_csum_disc above).  Tested under slock: the
			 * drop clears this page under it after registering.
			 * A CRC found there the worker landed meanwhile: the
			 * page may have been written back since, so it is
			 * written again before the trim (PCLEAR) */
			bool had = false, hit = guard &&
				raidkm_csum_in_discard(c, member, blk);

			if (hit)
				had = raidkm_csum_clear_slot_locked(s, pg, blk);
			else
				raidkm_csum_set_slot(s, pg, blk, crc);
			spin_unlock(&pg->slock);
			rcu_read_unlock();
			if (had)
				raidkm_csum_park_clear(c, s, pk);
			return;
		}
		spin_unlock(&pg->slock);
	}
	rcu_read_unlock();
	if (guard && raidkm_csum_in_discard(c, member, blk)) {
		raidkm_csum_park_clear(c, s, pk);
		return;
	}
	/* Bounded park: at the per-shard cap, THROTTLE the writer until the
	 * worker drains below it.  ops_run_io may sleep (GFP_NOIO below is
	 * precedent), and the worker's progress -- region faults straight to
	 * member devices -- does not depend on the blocked stripe path, so
	 * this is pure backpressure, not a deadlock cycle.  The timeout is an
	 * escape hatch: briefly exceeding a soft cap beats wedging writes if
	 * the worker is stalled (e.g. failing-member region I/O).  The
	 * supersede path above replaces in place and never counts. */
	if (atomic_read(&s->pending_nr) >= RAIDKM_CSUM_PENDING_MAX) {
		queue_work(c->wq, &s->work);
		wait_event_timeout(s->pending_waitq,
				   atomic_read(&s->pending_nr) <
					RAIDKM_CSUM_PENDING_MAX,
				   5 * HZ);
	}
	/* GFP_NOIO, not NOWAIT: a failed insert leaves the on-region slot
	 * STALE (a false mismatch waiting to happen), so try as hard as the
	 * old kzalloc(GFP_NOIO) sreq path did.  ops_run_io context may
	 * reclaim (no fs/io recursion). */
	if (xa_err(xa_store(&s->pending, pk, xa_mk_value(crc), GFP_NOIO)))
		return;
	atomic_inc(&s->pending_nr);
parked:
	/* parked, then tested, then queued: a range registered before the
	 * test is seen here (and the CRC, landed or not, replaced by PCLEAR);
	 * one after it, the drop's scan of `pending` erases the entry */
	smp_mb();
	if (guard && raidkm_csum_in_discard(c, member, blk)) {
		raidkm_csum_park_clear(c, s, pk);
		return;
	}
	queue_work(c->wq, &s->work);
}

/* Every CRC store, in any of its forms (a slot written, a parked store, a
 * slot emptied for a discard), then opens the write-back epoch or joins the
 * open one: the store is visible (the page dirty, or the entry parked) before
 * raidkm_csum_epoch_note() tests the epoch.  It is pinned throughout
 * (raidkm_csum_epoch_pin): a store with no write of its own behind it
 * (reshape, rebuild, declustered copy, re-derive) could otherwise sit in the
 * cache while md marks the array clean -- before its note opens the epoch, or
 * after it joined one whose opener has not taken the epoch's reference
 * yet. */
static void raidkm_csum_store(struct r5conf *conf, int member,
			      unsigned long blk, u32 crc)
{
	bool pin = raidkm_csum_epoch_pin(conf);

	raidkm_csum_store_one(conf, member, blk, crc);
	raidkm_csum_epoch_note(conf);
	raidkm_csum_bmh_mark(conf, blk);
	raidkm_csum_epoch_unpin(conf, pin);
}

/* read-only: this module takes native checksums together with the row map
 * (and snapshots).  mdadm --create looks for it before it writes members. */
static bool rowmap_csum = true;
module_param(rowmap_csum, bool, 0444);
MODULE_PARM_DESC(rowmap_csum,
		 "read-only: native checksums (--checksum) work with the row map (--row-map, --snapshots)");

/* testing only: let member discards go out with the CRCs of the trimmed
 * blocks still in place, to show the suite catches the false mismatches */
static bool csum_test_no_discard_drop;
module_param(csum_test_no_discard_drop, bool, 0644);
MODULE_PARM_DESC(csum_test_no_discard_drop,
		 "TESTING ONLY: do not drop the native CRCs of blocks the members are sent a discard for");

/* testing only: the old order, rows U before their CRCs are dropped (the
 * map may reach the disk first), and a pause before each drop that holds
 * that window open (raidkm-test-rowmap.sh T19) */
static bool csum_test_u_first;
module_param(csum_test_u_first, bool, 0644);
MODULE_PARM_DESC(csum_test_u_first,
		 "TESTING ONLY: mark discarded rows unwritten before their native CRCs are dropped");
static unsigned int csum_test_drop_delay_ms;
module_param(csum_test_drop_delay_ms, uint, 0644);
MODULE_PARM_DESC(csum_test_drop_delay_ms,
		 "TESTING ONLY: sleep this long before dropping the native CRCs of discarded rows");

/*
 * Native checksums, discard: the members are about to be sent a discard of
 * device rows [first_row, last_row) (one chunk of every member each), after
 * which the blocks read back as zeroes.  Their CRCs go first, and on disk,
 * not just in the cache: the region is written back lazily, so a crash would
 * leave the old CRCs over the trimmed blocks, and with the row map nothing
 * re-derives them (a resync skips U rows).  On every present member: the
 * resident pages' slots and the parked stores of those blocks are cleared,
 * the whole region pages in the range are zeroed on disk (generation 0:
 * never written), and the partial pages at its ends are rewritten.
 *
 * Sleeps on region I/O, so it runs on a workqueue (raidkm_csum_drop_rows()
 * below).  False: a member's region could not be written, and the caller
 * must not send the discard down (the slots cleared so far only skip
 * verify: the safe direction).  A write that races the discard on the same
 * blocks may store a CRC the trim then invalidates; a write and a discard
 * of one block at once have no defined result anyway.
 */
static bool raidkm_csum_drop_rows_io(struct r5conf *conf, u64 first_row,
				     u64 last_row)
{
	struct raidkm_csum_cache *c = conf->csum;
	unsigned long nb = conf->chunk_sectors >> RAID5_STRIPE_SHIFT(conf);
	unsigned long pp = RAIDKM_CSUM_PER_PAGE, ps = PAGE_SIZE >> 9;
	unsigned long b0 = first_row * nb, b1 = last_row * nb;
	/* pages touched [p0, p1), of them whole [f0, f1) */
	unsigned long p0 = b0 / pp, p1 = DIV_ROUND_UP(b1, pp);
	unsigned long f0 = DIV_ROUND_UP(b0, pp), f1 = b1 / pp;
	bool ok = true;
	unsigned int i;
	int m;

	if (!c || first_row >= last_row)
		return true;
	mutex_lock(&c->drop_mutex);
	spin_lock(&c->drop_lock);
	c->drop_b0 = b0;
	c->drop_b1 = b1;
	WRITE_ONCE(c->drop_seq, c->drop_seq + 1);
	spin_unlock(&c->drop_lock);

	/* in core; a page faulted in from here on clears the range itself */
	for (i = 0; i < c->nr_shards; i++) {
		struct raidkm_csum_shard *s = &c->shards[i];
		struct raidkm_csum_page *pg;
		unsigned long k;
		bool woke = false;
		void *e;

		mutex_lock(&s->lock);
		for (m = 0; m < conf->raid_disks; m++) {
			unsigned long mk = (unsigned long)m << 40;

			xa_for_each_range(&s->pages, k, pg, mk + p0,
					  mk + p1 - 1) {
				spin_lock(&pg->slock);
				raidkm_csum_drop_range_locked(c, k,
						page_address(pg->page));
				spin_unlock(&pg->slock);
			}
			xa_for_each_range(&s->pending, k, e, mk + b0,
					  mk + b1 - 1) {
				e = xa_erase(&s->pending, k);
				if (e) {
					atomic_dec(&s->pending_nr);
					if (e == RAIDKM_CSUM_PCLEAR)
						raidkm_csum_clear_done(c);
					woke = true;
				}
			}
		}
		mutex_unlock(&s->lock);
		if (woke)
			wake_up(&s->pending_waitq);
	}

	/* on disk */
	for (m = 0; conf->csum_disk && m < conf->raid_disks; m++) {
		struct md_rdev *rdev = raidkm_csum_rdev_get(conf, m);
		unsigned long mk = (unsigned long)m << 40, p, np, ends[2];
		sector_t rstart, rsec;
		int j;

		if (!rdev)
			continue;
		if (!raidkm_csum_region(conf, rdev, &rstart, &rsec)) {
			rdev_dec_pending(rdev, conf->mddev);
			continue;		/* no region: in core only */
		}
		np = rsec / ps;
		if (min(f1, np) > f0 &&
		    (blkdev_issue_zeroout(rdev->bdev, rstart + f0 * ps,
					  (min(f1, np) - f0) * ps, GFP_NOIO, 0) ||
		     blkdev_issue_flush(rdev->bdev)))
			ok = false;
		rdev_dec_pending(rdev, conf->mddev);

		/* the partial pages at the ends: read, clear, write (FUA) */
		ends[0] = p0 < f0 || f0 >= f1 ? p0 : ULONG_MAX;
		ends[1] = p1 - 1 >= f1 && p1 - 1 != ends[0] ? p1 - 1 : ULONG_MAX;
		for (j = 0; j < 2; j++) {
			struct raidkm_csum_shard *s;
			struct raidkm_csum_page *pg;

			p = ends[j];
			if (p == ULONG_MAX || p >= np)
				continue;
			s = &c->shards[p % c->nr_shards];
			mutex_lock(&s->lock);
			pg = raidkm_csum_get(s, mk | p);	/* clears on fault */
			if (pg) {
				spin_lock(&pg->slock);
				raidkm_csum_drop_range_locked(c, mk | p,
						page_address(pg->page));
				raidkm_csum_dirty(s, pg);
				spin_unlock(&pg->slock);
				if (!raidkm_csum_page_flush(s, pg))
					ok = false;
			} else {
				ok = false;
			}
			mutex_unlock(&s->lock);
		}
	}

	spin_lock(&c->drop_lock);
	c->drop_b0 = c->drop_b1 = 0;
	WRITE_ONCE(c->drop_seq, c->drop_seq + 1);
	spin_unlock(&c->drop_lock);
	mutex_unlock(&c->drop_mutex);
	return ok;
}

struct raidkm_csum_drop_work {
	struct work_struct	work;
	struct r5conf		*conf;
	u64			first_row, last_row;
	bool			ok;
};

static void raidkm_csum_drop_fn(struct work_struct *w)
{
	struct raidkm_csum_drop_work *d =
		container_of(w, struct raidkm_csum_drop_work, work);

	d->ok = raidkm_csum_drop_rows_io(d->conf, d->first_row, d->last_row);
}

/* The discard path is inside submit_bio (raid5_make_request): bios issued
 * from here sit on current->bio_list until it returns, so waiting on region
 * I/O here would never end.  The drop runs on the csum bypass workqueue
 * (WQ_MEM_RECLAIM, not the shard workers it takes the locks of) and the
 * discard waits for it. */
static bool raidkm_csum_drop_rows(struct r5conf *conf, u64 first_row,
				  u64 last_row)
{
	struct raidkm_csum_drop_work d = {
		.conf = conf, .first_row = first_row, .last_row = last_row,
	};

	if (!conf->csum || first_row >= last_row)
		return true;
	if (unlikely(READ_ONCE(csum_test_drop_delay_ms)))
		msleep(READ_ONCE(csum_test_drop_delay_ms));
	INIT_WORK_ONSTACK(&d.work, raidkm_csum_drop_fn);
	queue_work(conf->csum->abio_wq, &d.work);
	flush_work(&d.work);
	destroy_work_on_stack(&d.work);
	return d.ok;
}

/* Add to @keys[0..nk) (distinct, at most RAIDKM_CSUM_RA_BATCH) the region
 * pages a stripe's verify and stores use, all at one page index: those of
 * the blocks being verified (read map) and, with writes queued, those of
 * the blocks to be written and the parity (write map), whose stores come
 * next -- so they are faulted in one parallel batch
 * (raidkm_csum_fault_batch).  A hint only (towrite read unlocked): a wrong
 * guess costs a page read, never correctness.  Returns the new count. */
static unsigned int raidkm_csum_stripe_keys(struct r5conf *conf,
					    struct stripe_head *sh,
					    unsigned long *keys, unsigned int nk)
{
	unsigned long k, blk = raidkm_csum_blkidx(conf, sh->sector);
	bool wr = false;
	unsigned int j;
	int i, t;

	if (READ_ONCE(csum_test_no_group_fault))
		return nk;
	for (i = 0; i < sh->disks; i++)
		if (READ_ONCE(sh->dev[i].towrite))
			wr = true;
	for (i = 0; i < sh->disks; i++) {
		struct r5dev *dev = &sh->dev[i];
		int pd[2] = { -1, -1 };

		if (test_bit(R5_CsumPending, &dev->flags))
			pd[0] = raidkm_sh_pdisk(conf, sh, i);
		if (wr && (READ_ONCE(dev->towrite) || is_parity_disk(sh, i)))
			pd[1] = raidkm_sh_pdisk_w(conf, sh, i);
		for (t = 0; t < 2 && nk < RAIDKM_CSUM_RA_BATCH; t++) {
			if (pd[t] < 0)
				continue;
			k = raidkm_csum_key(pd[t], blk);
			for (j = 0; j < nk && keys[j] != k; j++)
				;
			if (j == nk)
				keys[nk++] = k;
		}
	}
	return nk;
}

/* Verify one stripe's R5_CsumPending blocks (workqueue, sleepable).  Blocks
 * that could not be verified inline at completion land here: the tag fetch may
 * block, and this pass doubles as the RECHECK for an inline mismatch (under
 * the shard lock, pending-aware) -- only a mismatch confirmed here feeds the
 * shipped R5_ReadError/R5_IntegrityHeal heal.  Data AND parity are verified
 * (matches the load-all path). */
static void raidkm_csum_verify_stripe(struct raidkm_csum_shard *s,
				      struct stripe_head *sh)
{
	struct r5conf *conf = s->cache->conf;
	bool rederive = raidkm_csum_rederive(conf);
	int i;

	mutex_lock(&s->lock);
	/* after the worker's group batch too: that one is capped (keys,
	 * the shard's read limit), and what it missed would otherwise
	 * fault one synchronous read at a time; resident pages cost a
	 * lookup here */
	if (!rederive) {
		unsigned long keys[RAIDKM_CSUM_RA_BATCH];
		unsigned int nk = raidkm_csum_stripe_keys(conf, sh, keys, 0);

		if (nk > 1)
			raidkm_csum_fault_batch(s, keys, nk);
	}
	for (i = 0; i < sh->disks; i++) {
		struct r5dev *dev = &sh->dev[i];
		struct raidkm_csum_page *pg;
		unsigned long blk;
		u32 want, got;
		int pd;

		if (!test_bit(R5_CsumPending, &dev->flags))
			continue;
		if (!test_bit(R5_UPTODATE, &dev->flags))
			/* The endio raises the gate BEFORE R5_UPTODATE (so
			 * analyse never sees an unverified UPTODATE block);
			 * we can observe that window via an early queue.  Do
			 * NOT clear the gate -- that endio queues the stripe
			 * again once R5_UPTODATE is visible, and this dev is
			 * verified on that pass. */
			continue;
		blk = raidkm_csum_blkidx(conf, sh->sector);
		/* declustered: key by the PHYSICAL disk the block was read
		 * from (read map; monotone marks make the recompute match the
		 * issued bio -- same argument the endio rdev lookup uses). */
		pd = raidkm_sh_pdisk(conf, sh, i);
		if (rederive) {
			/* resync: refresh an EXISTING stale entry; a miss stays
			 * absent so --create resync doesn't store CRC-of-zeros. */
			pg = raidkm_csum_get(s, raidkm_csum_key(pd, blk));
			if (pg && test_bit(STRIPE_SYNCING, &sh->state) &&
			    raidkm_csum_get_slot(pg, blk, &want)) {
				spin_lock(&pg->slock);
				raidkm_csum_set_slot(s, pg, blk,
					raidkm_block_crc(conf, dev->page, dev->offset));
				spin_unlock(&pg->slock);
				/* not an epoch's: the resync checkpoint
				 * waits for it (raidkm_csum_sync_note) */
				raidkm_csum_sync_note(conf);
			}
		} else if (raidkm_csum_expected(s, pd, blk, &want)) {
			got = raidkm_block_crc(conf, dev->page, dev->offset);
			if (got != want) {
				pr_warn_ratelimited("md/raid:%s: native csum mismatch disk %d sector %llu (want %08x got %08x)\n",
					mdname(conf->mddev), pd,
					(unsigned long long)sh->sector, want, got);
				clear_bit(R5_UPTODATE, &dev->flags);
				set_bit(R5_ReadError, &dev->flags);
				if (!is_parity_disk(sh, i))
					set_bit(R5_IntegrityHeal, &dev->flags);
			}
		}
		/* Lower the gate LAST.  R5_CsumPending is the ONLY fence that
		 * keeps analyse_stripe/handle_stripe (reachable concurrently
		 * via raid5_sync_request's and retry_aligned_read's direct
		 * handle_stripe calls) from consuming this block -- Wantfill
		 * to the reader, or as a reconstruction source -- and the
		 * expected-CRC lookup above may BLOCK on a region fault.
		 * Clearing before the verdict (the old test_and_clear at the
		 * top) opened a multi-ms window serving unverified data.
		 * Same-word bitops order this after the verdict flags. */
		clear_bit(R5_CsumPending, &dev->flags);
	}
	mutex_unlock(&s->lock);
}

/* Land parked store @e of block key @idx (raidkm_csum_pkey) in shard @s: its
 * CRC into the region page, faulted in if need be, then the entry erased
 * unless a newer store replaced it meanwhile.  Sleeps (region I/O).  The
 * shard worker lands them, and so does an epoch's pass (raidkm_csum_land_all),
 * which must not wait for the worker under a store flood. */
static void raidkm_csum_land(struct raidkm_csum_shard *s, unsigned long idx,
			     void *e)
{
	struct r5conf *conf = s->cache->conf;
	int member = idx >> 40;
	unsigned long blk = idx & ((1UL << 40) - 1);
	struct raidkm_csum_page *pg;

	mutex_lock(&s->lock);
	/* still parked?  raidkm_csum_drop_rows() erases entries under this
	 * lock: landing one it erased would put a dropped CRC back */
	if (xa_load(&s->pending, idx) != e) {
		mutex_unlock(&s->lock);
		return;
	}
	pg = raidkm_csum_get(s, raidkm_csum_key(member, blk));
	if (pg && e == RAIDKM_CSUM_PCLEAR) {
		/* a block being discarded: empty, on disk before the discard
		 * attaches (raidkm_csum_disc) */
		spin_lock(&pg->slock);
		raidkm_csum_clear_slot_locked(s, pg, blk);
		spin_unlock(&pg->slock);
		if (test_bit(RAIDKM_CSUM_P_DIRTY, &pg->flags) &&
		    !raidkm_csum_page_flush(s, pg))
			pr_warn_ratelimited("md/raid:%s: native csum: a CRC of a block being discarded could not be cleared on disk\n",
					    mdname(conf->mddev));
	} else if (pg) {
		spin_lock(&pg->slock);
		raidkm_csum_set_slot(s, pg, blk, (u32)xa_to_value(e));
		spin_unlock(&pg->slock);
	} else if (e == RAIDKM_CSUM_PCLEAR) {
		pr_warn_ratelimited("md/raid:%s: native csum: a CRC of a block being discarded could not be cleared\n",
				    mdname(conf->mddev));
	}
	mutex_unlock(&s->lock);
	/* slot-store BEFORE pending-erase (pairs with peek's pending-then-slot
	 * order); erase only if a newer store hasn't replaced the entry.  OOM
	 * (pg NULL) drops the store: the on-region slot stays STALE, which a
	 * later read false-mismatches on and the confirmed heal-rewrite then
	 * repairs.  Landed twice (the worker and a pass), an entry is set twice
	 * to the same value and erased once. */
	if (xa_cmpxchg(&s->pending, idx, e, NULL, GFP_NOWAIT) == e) {
		atomic_dec(&s->pending_nr);
		if (e == RAIDKM_CSUM_PCLEAR)
			raidkm_csum_clear_done(s->cache);
	}
}

/* One shard's worker: land parked stores into faulted-in region pages, verify
 * deferred stripes, re-handle each.  Landing stores first is HOUSEKEEPING, not
 * ordering -- every verify path consults `pending` directly -- it just keeps
 * the xarray small.  Per-shard single-instance (a work_struct runs once at a
 * time); different shards run concurrently (max_active = nr_shards). */
static void raidkm_csum_work_fn(struct work_struct *w)
{
	struct raidkm_csum_shard *s = container_of(w, struct raidkm_csum_shard, work);
	struct r5conf *conf = s->cache->conf;

	for (;;) {
		struct stripe_head *sh = NULL, *shs[RAIDKM_CSUM_VBATCH];
		unsigned int nsh = 0;
		unsigned long flags, idx;
		int budget = 256;
		bool did = false;
		void *e;

		xa_for_each(&s->pending, idx, e) {
			raidkm_csum_land(s, idx, e);
			did = true;
			if (!--budget)
				/* bounded pass: a sustained store flood must
				 * not starve the queued verifies below (each
				 * one is a PARKED read) */
				break;
		}
		if (did)
			wake_up(&s->pending_waitq);	/* writers at the cap */

		/* up to RAIDKM_CSUM_VBATCH queued stripes at a time: the
		 * region pages of all of them are faulted in one parallel
		 * batch (capped: raidkm_csum_fault_batch) before they are
		 * verified one by one; each verify batches what it missed */
		spin_lock_irqsave(&s->qlock, flags);
		while (nsh < RAIDKM_CSUM_VBATCH && !list_empty(&s->vstripes)) {
			sh = list_first_entry(&s->vstripes, struct stripe_head, csum_list);
			list_del_init(&sh->csum_list);
			shs[nsh++] = sh;
		}
		spin_unlock_irqrestore(&s->qlock, flags);
		if (nsh) {
			bool pre = nsh > 1 && !raidkm_csum_rederive(conf);
			unsigned int i;

			if (pre) {
				unsigned long keys[RAIDKM_CSUM_RA_BATCH];
				unsigned int nk = 0;

				for (i = 0; i < nsh; i++)
					nk = raidkm_csum_stripe_keys(conf, shs[i],
								     keys, nk);
				if (nk > 1) {
					mutex_lock(&s->lock);
					raidkm_csum_fault_batch(s, keys, nk);
					mutex_unlock(&s->lock);
				}
			}
			for (i = 0; i < nsh; i++) {	/* in queue order */
				sh = shs[i];
				raidkm_csum_verify_stripe(s, sh);
				set_bit(STRIPE_HANDLE, &sh->state);
				raid5_release_stripe(sh);	/* the ref taken at queue */
			}
			md_wakeup_thread(conf->mddev->thread);
			continue;
		}
		if (!did)
			break;
	}
}

/* Queue a stripe with R5_CsumPending blocks for the shard worker.  Called from
 * raid5_end_read_request (interrupt context -- hence irqsave) when the inline
 * verify could not decide, and from handle_stripe as a backstop; the worker
 * verifies, sets STRIPE_HANDLE and re-handles.  The list_empty check dedups
 * concurrent queuers; R5_CsumPending is set before queueing, so a worker that
 * dequeued just before a second queue attempt still sees the new flag (and a
 * rare double verify is a no-op). */
static void raidkm_csum_queue_verify(struct r5conf *conf, struct stripe_head *sh)
{
	struct raidkm_csum_cache *c = conf->csum;
	struct raidkm_csum_shard *s =
		raidkm_csum_shard_for(c, raidkm_csum_blkidx(conf, sh->sector));
	unsigned long flags;
	bool queued = false;

	spin_lock_irqsave(&s->qlock, flags);
	if (list_empty(&sh->csum_list)) {
		atomic_inc(&sh->count);			/* hold across the verify */
		list_add_tail(&sh->csum_list, &s->vstripes);
		queued = true;
	}
	spin_unlock_irqrestore(&s->qlock, flags);
	if (queued)
		queue_work(c->wq, &s->work);
}

/* An epoch's pass: land every store parked in @s so far.  Not by
 * flush_workqueue(): the shard worker runs as long as stores keep parking,
 * and a pass would wait out a whole store flood.  One sweep: a store parked
 * before the epoch closed is in `pending` when the sweep starts (see
 * raidkm_csum_epoch_note); one parked during it is in the next epoch, landed
 * or not. */
static void raidkm_csum_land_all(struct raidkm_csum_shard *s)
{
	unsigned long idx;
	void *e;

	if (!atomic_read(&s->pending_nr))
		return;
	xa_for_each(&s->pending, idx, e) {
		raidkm_csum_land(s, idx, e);
		cond_resched();
	}
	wake_up(&s->pending_waitq);		/* writers at the cap */
}

/* Write every dirty page back to its region, then flush every member's
 * cache: at a stop (before the conf's rdevs are freed), at md's quiesce, and
 * as an epoch's pass (@live: the array serves I/O meanwhile). */
static void raidkm_csum_writeback(struct r5conf *conf, bool live)
{
	struct raidkm_csum_cache *c = conf->csum;
	struct md_rdev *rdev;
	struct raidkm_csum_page *pg;
	unsigned long key;
	unsigned int i;

	if (!c || !conf->csum_disk)
		return;
	if (!live)
		flush_workqueue(c->wq);			/* land parked stores */
	for (i = 0; i < c->nr_shards; i++) {
		struct raidkm_csum_shard *s = &c->shards[i];
		struct raidkm_csum_page *batch[RAIDKM_CSUM_WB_BATCH];
		unsigned int n = 0;

		if (live)
			raidkm_csum_land_all(s);
		/* in batches (raidkm_csum_flush_batch): a full-coverage cache
		 * holds ~1 page per 4 MiB of member capacity, and one FUA
		 * write per page made a stop or quiesce take minutes.  The
		 * lock is dropped between batches: a pass may write thousands
		 * of pages of a shard, and its worker (faults, landings,
		 * verifies) must not wait for all of them.  A page dirtied
		 * after the walk passed it is in the next epoch.  Only the
		 * marked pages are visited (raidkm_csum_dirty); a mark left on
		 * a page written back since is dropped here. */
		key = 0;
		mutex_lock(&s->lock);
		for (pg = xa_find(&s->pages, &key, ULONG_MAX,
				  RAIDKM_CSUM_XA_DIRTY); pg;
		     pg = xa_find_after(&s->pages, &key, ULONG_MAX,
					RAIDKM_CSUM_XA_DIRTY)) {
			if (!test_bit(RAIDKM_CSUM_P_DIRTY, &pg->flags)) {
				raidkm_csum_unmark_clean(s, &pg, 1);
				continue;
			}
			batch[n++] = pg;
			if (n == RAIDKM_CSUM_WB_BATCH) {
				raidkm_csum_flush_batch(s, batch, n);
				raidkm_csum_unmark_clean(s, batch, n);
				n = 0;
				mutex_unlock(&s->lock);
				cond_resched();
				mutex_lock(&s->lock);
			}
		}
		raidkm_csum_flush_batch(s, batch, n);
		raidkm_csum_unmark_clean(s, batch, n);
		mutex_unlock(&s->lock);
	}
	/* then every member's cache, once: the pages above, and what
	 * eviction wrote back without a flush since the array started */
	for (i = 0; i < max(conf->raid_disks, conf->previous_raid_disks); i++) {
		/* the members region pages are written to (as
		 * raidkm_csum_page_flush); this may run from mddev_suspend
		 * without reconfig_mutex */
		rdev = raidkm_csum_rdev_get(conf, i);
		if (!rdev)
			continue;
		if (blkdev_issue_flush(rdev->bdev)) {
			pr_warn_ratelimited("md/raid:%s: native csum: cache flush failed %pg\n",
					    mdname(conf->mddev), rdev->bdev);
			md_error(conf->mddev, rdev);
		}
		rdev_dec_pending(rdev, conf->mddev);
	}
}

/* Plan A for the CRC write-back lag (notes csum-crash-lag-plan-a-2026-11-06.md,
 * after hotfix H, csum-crash-lag-2026-11-05.md).  The region is written back
 * lazily, and a crash re-derives CRCs only over the resync's scope, which md
 * shrinks by itself: safe mode marks the superblock clean ~200 ms after the
 * last write (no resync at all), and an in_sync array's superblock records
 * the resync's checkpoints.  Both need md's set_in_sync(), which succeeds
 * only with writes_pending at zero.
 *
 * So every CRC store opens a write-back epoch, or joins the open one: the
 * first store of an epoch takes one writes_pending reference (and marks an
 * in_sync array dirty, as md_write_start() would), and the epoch's pass
 * closes it, writes every dirty page back with one cache flush per member
 * (raidkm_csum_writeback) and only then drops the reference.  The pass runs
 * after csum_epoch_quiet_ms without a store, or csum_epoch_max_ms after the
 * epoch opened under steady stores.  An idle array goes clean about a pass
 * later than a plain one, and a crash of an idle array needs no resync.
 *
 * Store vs pass (the store-buffer pattern): a store makes itself visible
 * (slot + DIRTY under pg->slock, or the parked entry), then smp_mb(), then
 * tests EPOCH_OPEN; the pass clears EPOCH_OPEN, then smp_mb(), then drains the
 * parked stores and snapshots every DIRTY page.  Either the pass sees the
 * store, or the store sees EPOCH_OPEN clear and opens the next epoch, whose
 * reference keeps the array dirty until that epoch's pass.  A store racing a
 * page's snapshot re-sets DIRTY after it (raidkm_csum_snapshot), so it is in
 * the next epoch, which it opened or will open.
 *
 * A resync's re-derived CRCs (step 2) are not an epoch's: they must not hold
 * the array dirty, or md would record no checkpoint while it resyncs.  md
 * moves its checkpoint, and ends the resync, only with recovery_active at 0;
 * the first re-derive after a sync pass counts one sector there, and the
 * pass (raidkm_csum_sync_fn) writes the CRCs back before it gives it back
 * (raidkm_csum_sync_note).  A crash resumes the resync at a checkpoint
 * whose CRCs below are on disk.
 *
 * The write-intent bitmap (step 3): md clears a chunk's bit seconds after its
 * last write, possibly before its CRCs are written back.  A store also holds
 * the bitmap chunk of its block (raidkm_csum_bmh_mark) until a pass that
 * began after the store has written the CRCs back, so an unclean start
 * resyncs by the bitmap again (and re-derives over its dirty bits); reads
 * still go unverified until that resync completes (csum_fullsync).  The row
 * map still skips U rows (their CRCs were dropped on disk before they became
 * U). */
static bool csum_test_no_hold;	/* testing only: the old behaviour */
module_param(csum_test_no_hold, bool, 0644);
MODULE_PARM_DESC(csum_test_no_hold,
		 "TESTING ONLY: let md mark a native-csum array clean and scope its resync by the bitmap (CRCs may lag on disk)");

static unsigned int csum_epoch_quiet_ms = 100;
module_param(csum_epoch_quiet_ms, uint, 0644);
MODULE_PARM_DESC(csum_epoch_quiet_ms,
		 "native csum: write the CRCs back this many ms after the last store (then md may mark the array clean)");

static unsigned int csum_epoch_max_ms = 5000;
module_param(csum_epoch_max_ms, uint, 0644);
MODULE_PARM_DESC(csum_epoch_max_ms,
		 "native csum: under steady writes, write the CRCs back at least this often (ms)");

/* the open epoch's reference: md_write_start() without the wait for the
 * superblock (stores run in the stripe path; nothing has to wait for this
 * superblock write, and MD_SB_CHANGE_PENDING would defer every stripe in
 * handle_stripe() until md wrote it, which a store under reconfig_mutex in
 * raid5_quiesce() would never let happen) */
static void raidkm_csum_epoch_get(struct mddev *mddev)
{
	percpu_ref_get(&mddev->writes_pending);
	smp_mb();	/* as md_write_start(): matches the one in set_in_sync() */
}

/* an in_sync array with an open epoch: mark it dirty, as a write would */
static void raidkm_csum_epoch_dirty(struct mddev *mddev)
{
	bool changed = false;

	if (!md_is_rdwr(mddev))
		return;
	spin_lock(&mddev->lock);
	if (mddev->in_sync) {
		mddev->in_sync = 0;
		set_bit(MD_SB_CHANGE_CLEAN, &mddev->sb_flags);
		md_wakeup_thread(mddev->thread);
		changed = true;
	}
	spin_unlock(&mddev->lock);
	if (changed)
		sysfs_notify_dirent_safe(mddev->sysfs_state);
}

/* After a store (raidkm_csum_store and the re-derive): open the epoch or
 * join the open one.  Stores run in sleepable context. */
static void raidkm_csum_epoch_note(struct r5conf *conf)
{
	struct raidkm_csum_cache *c = conf->csum;
	struct mddev *mddev = conf->mddev;
	unsigned long now = jiffies;

	if (!conf->csum_epoch)
		return;
	smp_mb();	/* the store visible before the test (see above) */
	if (READ_ONCE(c->epoch_last) != now)
		WRITE_ONCE(c->epoch_last, now);
	/* the reference and the start before the bit (test_and_set_bit is
	 * fully ordered): a pass that sees the epoch open -- one already
	 * queued for left-over bitmap entries may run at once -- puts a
	 * reference that is there, and reads this epoch's start.  A store
	 * that loses the race gives its reference back; its start (a jiffy
	 * or so later) only moves the ceiling that much. */
	if (!test_bit(RAIDKM_CSUM_EPOCH_OPEN, &c->epoch_flags)) {
		raidkm_csum_epoch_get(mddev);
		WRITE_ONCE(c->epoch_start, now);
		if (test_and_set_bit(RAIDKM_CSUM_EPOCH_OPEN, &c->epoch_flags))
			percpu_ref_put(&mddev->writes_pending);
		else
			queue_delayed_work(system_unbound_wq, &c->epoch_dw,
				msecs_to_jiffies(min(csum_epoch_quiet_ms,
						     csum_epoch_max_ms)));
	}
	/* also with the epoch open: md forces an array clean at a stop or
	 * --readonly (__md_stop_writes) whatever writes_pending says, and
	 * md_run() starts every array in_sync */
	if (unlikely(READ_ONCE(mddev->in_sync) ||
		     READ_ONCE(mddev->sync_checkers)))
		raidkm_csum_epoch_dirty(mddev);
}

/* Step 3.  Bitmap chunks, in member sectors (raid5's bitmap offsets; a
 * block's CRC slot is keyed by its stripe's member sector, declustered rows
 * too).  md's chunk size is a power of two and changes only with the bitmap,
 * which md swaps only suspended: not while an entry pins active_io. */
static unsigned int raidkm_csum_bmh_shift(struct mddev *mddev)
{
	return ilog2(max_t(unsigned long,
			   mddev->bitmap_info.chunksize >> SECTOR_SHIFT, 1));
}

static void raidkm_csum_bmh_range(struct r5conf *conf, unsigned long chunk,
				  sector_t *sector, unsigned long *sectors)
{
	unsigned int shift = raidkm_csum_bmh_shift(conf->mddev);
	sector_t s = (sector_t)chunk << shift;
	sector_t n = (sector_t)1 << shift;

	*sector = s;
	*sectors = s < conf->mddev->dev_sectors ?
		   min(n, conf->mddev->dev_sectors - s) : 0;
}

/* After a store of block @blk's CRC (after raidkm_csum_epoch_note, whose
 * barrier orders the store before the generation read): the block's bitmap
 * chunk is in the bitmap set of the current epoch generation.  The chunk,
 * not the region page's whole range: a data write set that bit on disk
 * before its member writes (the hold only keeps md from clearing it), and
 * a page's range would also hold chunks no store touched -- U rows, which
 * learn they are clean only from a sync (start_sync/close_sync).  A new entry pins
 * mddev->active_io: md swaps or removes a bitmap only suspended, and its
 * suspend waits for that reference, so the bitmap an entry's hold went to
 * is the one its release goes to.  A data write's store runs under its
 * bio's reference, so the pin is taken even while a suspend waits; a store
 * with no bio of its own behind it may find the array suspended and take no
 * hold (those -- reshape, rebuild, declustered copies -- do not rely on the
 * bitmap). */
static void raidkm_csum_bmh_mark(struct r5conf *conf, unsigned long blk)
{
	struct raidkm_csum_cache *c = conf->csum;
	struct mddev *mddev = conf->mddev;
	unsigned long idx, gen, v;
	void *e;

	if (!conf->csum_epoch || !READ_ONCE(mddev->bitmap))
		return;
	idx = ((sector_t)blk << RAID5_STRIPE_SHIFT(conf)) >>
	      raidkm_csum_bmh_shift(mddev);
	gen = READ_ONCE(c->epoch_gen);
	e = xa_load(&c->bmh, idx);
	if (e && xa_to_value(e) >> RAIDKM_CSUM_BMH_SHIFT == gen)
		return;
	mutex_lock(&c->bmh_lock);
	e = xa_load(&c->bmh, idx);
	if (e) {
		/* stored again: the hold now waits for this epoch's pass */
		v = xa_to_value(e);
		if (v >> RAIDKM_CSUM_BMH_SHIFT >= gen)
			goto out;
		xa_store(&c->bmh, idx,
			 xa_mk_value(gen << RAIDKM_CSUM_BMH_SHIFT |
				     (v & RAIDKM_CSUM_BMH_FLAGS)),
			 GFP_NOIO | __GFP_NOFAIL);
	} else if (percpu_ref_tryget(&mddev->active_io)) {
		if (!mddev->bitmap) {
			percpu_ref_put(&mddev->active_io);
			goto out;
		}
		xa_store(&c->bmh, idx, xa_mk_value(gen << RAIDKM_CSUM_BMH_SHIFT),
			 GFP_NOIO | __GFP_NOFAIL);
		queue_work(system_unbound_wq, &c->bmh_work);
	} else {
		goto out;
	}
	/* The epoch this store joined may have closed since (its pass ran
	 * its release while we waited for the lock, and found nothing left
	 * to pass again for): with none open, no pass is coming for this
	 * entry, so queue one.  Open, its pass releases under this lock
	 * after the test.  (A pass running now is queued to run again.) */
	if (!test_bit(RAIDKM_CSUM_EPOCH_OPEN, &c->epoch_flags))
		queue_delayed_work(system_unbound_wq, &c->epoch_dw,
				   msecs_to_jiffies(csum_epoch_quiet_ms));
out:
	mutex_unlock(&c->bmh_lock);
}

/* Take the bitmap holds of new entries (raidkm_bitmap_startwrite may sleep
 * on a full counter, so not in the store).  md clears a bit only after its
 * counter has sat at zero for a daemon pass or two (seconds), and the data
 * write that stored the CRC still counts there until it ends: the hold,
 * milliseconds later, is normally in time and sets no bit.  When it does
 * set one (a store with no write behind it, or a late hold), write the
 * bitmap out: md writes a page with a newly set bit only from an unplug
 * (raid5d does it for its own writes), and its daemon writes no page while
 * one is waiting for an unplug -- no bit of the array would reach the disk,
 * cleared ones neither, until the next data write. */
static void raidkm_csum_bmh_fn(struct work_struct *w)
{
	struct raidkm_csum_cache *c = container_of(w, struct raidkm_csum_cache,
						   bmh_work);
	struct r5conf *conf = c->conf;
	struct mddev *mddev = conf->mddev;
	unsigned long batch[16], idx, v, n;
	unsigned int nb, i;
	bool held = false;
	sector_t sector;
	void *e;

	/* Not under bmh_lock: start_write sleeps while a chunk's counter is
	 * full, until writes end -- whose stores may need the lock.  TAKING
	 * keeps a release off the entry (and its active_io pin, the bitmap's
	 * guard) until the hold is taken.  Each batch resumes after the last
	 * one's entries, not from 0: an entry added behind the cursor comes
	 * with a queue_work() of its own, which runs this again. */
	idx = 0;
	for (;;) {
		nb = 0;
		mutex_lock(&c->bmh_lock);
		for (e = xa_find(&c->bmh, &idx, ULONG_MAX, XA_PRESENT); e;
		     e = xa_find_after(&c->bmh, &idx, ULONG_MAX, XA_PRESENT)) {
			v = xa_to_value(e);
			if (v & RAIDKM_CSUM_BMH_FLAGS)
				continue;
			xa_store(&c->bmh, idx,
				 xa_mk_value(v | RAIDKM_CSUM_BMH_TAKING),
				 GFP_NOIO | __GFP_NOFAIL);
			batch[nb++] = idx;
			if (nb == ARRAY_SIZE(batch))
				break;
		}
		mutex_unlock(&c->bmh_lock);
		if (!nb)
			break;
		/* the next batch starts after this one's last entry (a chunk
		 * index: far below ULONG_MAX) */
		idx = batch[nb - 1] + 1;
		for (i = 0; i < nb; i++) {
			raidkm_csum_bmh_range(conf, batch[i], &sector, &n);
			if (n)
				raidkm_bitmap_startwrite(mddev, sector, n);
		}
		mutex_lock(&c->bmh_lock);
		for (i = 0; i < nb; i++) {
			v = xa_to_value(xa_load(&c->bmh, batch[i]));
			xa_store(&c->bmh, batch[i],
				 xa_mk_value((v & ~RAIDKM_CSUM_BMH_TAKING) |
					     RAIDKM_CSUM_BMH_HELD),
				 GFP_NOIO | __GFP_NOFAIL);
		}
		/* the bitmap stays while this reference is held, as while an
		 * entry pins active_io (one does now: the count is not 0) */
		if (!held)
			percpu_ref_get(&mddev->active_io);
		held = true;
		mutex_unlock(&c->bmh_lock);
	}
	if (!held)
		return;
	if (mddev->bitmap)
		mddev->bitmap_ops->unplug(mddev, true);
	percpu_ref_put(&mddev->active_io);
}

/* Release the entries of generations up to @gen: their pages were written
 * back by a pass that began after their stores (or by a quiesce's
 * write-back).  An entry whose hold was not taken yet needs none any more.
 *
 * The lock is dropped between batches of RAIDKM_CSUM_WB_BATCH entries: a
 * big array under scattered writes may hold thousands, and every store of
 * a new generation waits for the lock in raidkm_csum_bmh_mark().  Whether
 * an entry goes is decided by its generation, not by when the walk meets
 * it: a store that reads @gen or older before the flip is in this pass's
 * write-back (the barrier pairing of raidkm_csum_epoch_note), so its entry
 * may be released whether it was made before the walk, behind it or ahead
 * of it.  Passes do not overlap (one delayed work; the close cancels it
 * first). */
static void raidkm_csum_bmh_release(struct r5conf *conf, unsigned long gen)
{
	struct raidkm_csum_cache *c = conf->csum;
	unsigned long idx = 0, v, n;
	unsigned int nr = 0;
	sector_t sector;
	void *e;

	mutex_lock(&c->bmh_lock);
	for (e = xa_find(&c->bmh, &idx, ULONG_MAX, XA_PRESENT); e;
	     e = xa_find_after(&c->bmh, &idx, ULONG_MAX, XA_PRESENT)) {
		v = xa_to_value(e);
		/* a hold being taken: the next pass (the entry is left) */
		if (v >> RAIDKM_CSUM_BMH_SHIFT > gen ||
		    (v & RAIDKM_CSUM_BMH_TAKING))
			continue;
		if (v & RAIDKM_CSUM_BMH_HELD) {
			raidkm_csum_bmh_range(conf, idx, &sector, &n);
			if (n)
				raidkm_bitmap_endwrite(conf->mddev, sector, n,
						       true);
		}
		xa_erase(&c->bmh, idx);
		percpu_ref_put(&conf->mddev->active_io);
		if (++nr == RAIDKM_CSUM_WB_BATCH) {
			nr = 0;
			mutex_unlock(&c->bmh_lock);
			cond_resched();
			mutex_lock(&c->bmh_lock);
		}
	}
	mutex_unlock(&c->bmh_lock);
}

/* What md's safemode timer does when it fires (md_safemode_timeout): the
 * md thread tries set_in_sync() once.  The timer may have fired, and the try
 * failed, while the epoch held the array dirty, and nothing would try again
 * until the next write.  Not md_write_end(): that re-arms the timer, which
 * __md_stop_writes() deletes before it quiesces -- a pass running into a stop
 * would leave it armed past the mddev's life.  Nothing at safe_mode_delay 0
 * (md then never marks a running array clean). */
static void raidkm_csum_epoch_kick(struct mddev *mddev)
{
	if (mddev->external || !md_is_rdwr(mddev) || !mddev->safemode_delay)
		return;
	/* not fired yet: it tries when it does, after safe_mode_delay as
	 * the admin set it (md_write_end() re-arms it after every write) */
	if (timer_pending(&mddev->safemode_timer))
		return;
	if (!READ_ONCE(mddev->safemode))
		WRITE_ONCE(mddev->safemode, 1);
	md_wakeup_thread(mddev->thread);
}

/* The pass (system_unbound_wq; cancelled by raidkm_csum_epoch_close() before
 * md's thread or the conf go away). */
static void raidkm_csum_epoch_fn(struct work_struct *w)
{
	struct raidkm_csum_cache *c = container_of(to_delayed_work(w),
					struct raidkm_csum_cache, epoch_dw);
	struct r5conf *conf = c->conf;
	struct mddev *mddev = conf->mddev;
	bool open = test_bit(RAIDKM_CSUM_EPOCH_OPEN, &c->epoch_flags);
	unsigned long now, quiet, ceil, gen;
	bool fenced, closing;

	smp_rmb();	/* the bit, then its epoch's start (epoch_note) */
	now = jiffies;
	quiet = READ_ONCE(c->epoch_last) + msecs_to_jiffies(csum_epoch_quiet_ms);
	ceil = READ_ONCE(c->epoch_start) + msecs_to_jiffies(csum_epoch_max_ms);
	if (open && time_before(now, quiet) && time_before(now, ceil)) {
		queue_delayed_work(system_unbound_wq, &c->epoch_dw,
				   (time_before(quiet, ceil) ? quiet : ceil) - now);
		return;
	}
	/* an I/O of the array, as far as md's suspend is concerned: a grow
	 * replaces conf->disks (resize_stripes) and a member goes away only
	 * while the array is suspended, and mddev_suspend() waits for this
	 * reference.  Suspended now: bitmap entries pin active_io themselves
	 * (the suspend waits for this pass to release them, so go on with
	 * those as the fence); with none, look again shortly. */
	fenced = percpu_ref_tryget_live(&mddev->active_io);
	if (!fenced && xa_empty(&c->bmh)) {
		queue_delayed_work(system_unbound_wq, &c->epoch_dw,
				   msecs_to_jiffies(10));
		return;
	}
	/* a pass with no epoch open still runs for bitmap entries left
	 * behind (a store that raced the last flip of the generation) */
	closing = test_and_clear_bit(RAIDKM_CSUM_EPOCH_OPEN, &c->epoch_flags);
	if (!closing && xa_empty(&c->bmh)) {
		if (fenced)
			percpu_ref_put(&mddev->active_io);
		return;
	}
	gen = READ_ONCE(c->epoch_gen);
	WRITE_ONCE(c->epoch_gen, gen + 1);
	smp_mb();	/* the close and the new generation before the snapshots */
	raidkm_csum_writeback(conf, true);
	raidkm_csum_bmh_release(conf, gen);
	if (fenced)
		percpu_ref_put(&mddev->active_io);
	/* entries of a newer generation left (a store that raced the flip)
	 * and no epoch to pass them: pass again, or their holds -- and the
	 * active_io they pin, which a suspend waits for -- would stay until
	 * the next write */
	if (!xa_empty(&c->bmh) &&
	    !test_bit(RAIDKM_CSUM_EPOCH_OPEN, &c->epoch_flags))
		queue_delayed_work(system_unbound_wq, &c->epoch_dw,
				   msecs_to_jiffies(csum_epoch_quiet_ms));
	if (!closing)
		return;
	atomic64_inc(&c->nr_pass);
	percpu_ref_put(&mddev->writes_pending);
	/* no store since the close: md may have tried the clean mark during
	 * the pass and failed, and no write may come to make it try again
	 * (also after a pass at the ceiling, when the stores stopped right
	 * before it).  Under steady stores the next epoch is open already. */
	if (!test_bit(RAIDKM_CSUM_EPOCH_OPEN, &c->epoch_flags))
		raidkm_csum_epoch_kick(mddev);
}

/* md's quiesce and the stop, after raidkm_csum_writeback() wrote every page
 * back with no store possible since: close the open epoch without a pass.
 * True if one was open. */
static bool raidkm_csum_epoch_close(struct r5conf *conf)
{
	struct raidkm_csum_cache *c = conf->csum;

	if (!c || !conf->csum_epoch)
		return false;
	cancel_delayed_work_sync(&c->epoch_dw);
	/* no hold half taken (no store queues the work now) */
	cancel_work_sync(&c->bmh_work);
	WRITE_ONCE(c->epoch_gen, c->epoch_gen + 1);
	raidkm_csum_bmh_release(conf, ULONG_MAX);
	WARN_ON_ONCE(!xa_empty(&c->bmh));
	if (!test_and_clear_bit(RAIDKM_CSUM_EPOCH_OPEN, &c->epoch_flags))
		return false;
	percpu_ref_put(&conf->mddev->writes_pending);
	return true;
}

/* After a resync's re-derived CRC is in the cache (sleepable context): hold
 * md's checkpoint until a sync pass has written it.  Store-buffer order as
 * raidkm_csum_epoch_note: the slot is set before the test, the pass clears
 * SYNC_OPEN before its snapshots. */
static void raidkm_csum_sync_note(struct r5conf *conf)
{
	struct raidkm_csum_cache *c = conf->csum;

	if (!conf->csum_epoch)
		return;
	smp_mb();
	if (test_bit(RAIDKM_CSUM_SYNC_OPEN, &c->sync_flags))
		return;
	/* md_do_sync() waits for recovery_active to reach 0 before it moves
	 * a checkpoint or ends the resync; the re-deriving stripe's own
	 * sectors are still counted (its md_done_sync comes after this
	 * verify), so the count never touches 0 in between.  Counted BEFORE
	 * SYNC_OPEN is set: a pass (kicked, raidkm_csum_sync_kick) gives a
	 * sector back as soon as it sees the bit.  The loser of a race gives
	 * its own back. */
	raidkm_recovery_active_add(conf->mddev, 1);
	if (test_and_set_bit(RAIDKM_CSUM_SYNC_OPEN, &c->sync_flags)) {
		raidkm_md_done_sync(conf->mddev, 1, 1);
		return;
	}
	queue_delayed_work(system_unbound_wq, &c->sync_dw,
			   msecs_to_jiffies(csum_epoch_quiet_ms));
}

/* The sync pass.  No active_io fence, unlike the epoch's: while it holds
 * recovery_active md's resync thread runs, and md swaps no bitmap and starts
 * no reshape (resize_stripes) while a resync thread runs; a member's rdev is
 * pinned under RCU (raidkm_csum_flush_batch). */
static void raidkm_csum_sync_fn(struct work_struct *w)
{
	struct raidkm_csum_cache *c = container_of(to_delayed_work(w),
					struct raidkm_csum_cache, sync_dw);
	struct r5conf *conf = c->conf;

	if (!test_and_clear_bit(RAIDKM_CSUM_SYNC_OPEN, &c->sync_flags))
		return;
	smp_mb__after_atomic();	/* the close before the snapshots */
	raidkm_csum_writeback(conf, true);
	WRITE_ONCE(c->sync_last, jiffies);
	raidkm_md_done_sync(conf->mddev, 1, 1);
}

/* Kicked sync passes come at most this often (each writes back and
 * flushes every member) */
#define RAIDKM_CSUM_SYNC_GAP_MS	10

/* A sync completion left recovery_active at no more than the one sector
 * raidkm_csum_sync_note holds.  md_do_sync() issues nothing more until the
 * count reaches 0 when it throttles for other I/O (it waits for every
 * resync I/O in flight to end, about every 128 KiB per member, while the
 * array is not idle), moves a checkpoint or ends: it may be waiting for the
 * pass.  Run the pass now (or RAIDKM_CSUM_SYNC_GAP_MS after the last), not
 * csum_epoch_quiet_ms after the first re-derive: under foreground writes
 * that delay made a resync that re-derives CRCs ~10x slower.  At most 1,
 * not exactly: the row bands, the declustered population and the reshape
 * COW drivers report their sectors from inside raid5_sync_request(),
 * before md adds them, so the count is short by those then.  When md is not
 * waiting the pass only comes early, and when the last completion beat md's
 * add (its sectors not counted yet), md waits for the queued pass as
 * before.  Never from the pass itself (SYNC_OPEN is clear there), and not
 * after raidkm_csum_sync_close() (no sync I/O ends after a quiesce). */
static void raidkm_csum_sync_kick(struct r5conf *conf)
{
	struct raidkm_csum_cache *c = conf->csum;
	unsigned long now, at;

	if (!conf->csum_epoch ||
	    !test_bit(RAIDKM_CSUM_SYNC_OPEN, &c->sync_flags) ||
	    raidkm_recovery_active_read(conf->mddev) > 1)
		return;
	now = jiffies;
	at = READ_ONCE(c->sync_last) +
	     msecs_to_jiffies(min_t(unsigned int, RAIDKM_CSUM_SYNC_GAP_MS,
				    csum_epoch_quiet_ms));
	mod_delayed_work(system_unbound_wq, &c->sync_dw,
			 time_after(at, now) ? at - now : 0);
}

/* md_done_sync() for raidkm's sync I/O (every caller but the sync pass's
 * own give-back) */
static void raidkm_done_sync(struct mddev *mddev, int sectors, int ok)
{
	raidkm_md_done_sync(mddev, sectors, ok);
	raidkm_csum_sync_kick(mddev->private);
}

/* md's quiesce and the stop, after raidkm_csum_writeback(): give back a
 * held sector (no resync runs then: md quiesces before it starts one and
 * after it stopped it). */
static void raidkm_csum_sync_close(struct r5conf *conf)
{
	struct raidkm_csum_cache *c = conf->csum;

	if (!c || !conf->csum_epoch)
		return;
	/* clear before the cancel: a kick (gated on SYNC_OPEN) can then not
	 * re-arm sync_dw behind it.  A pass that won the bit gives its own
	 * sector back before the cancel returns. */
	if (test_and_clear_bit(RAIDKM_CSUM_SYNC_OPEN, &c->sync_flags))
		raidkm_md_done_sync(conf->mddev, 1, 1);
	cancel_delayed_work_sync(&c->sync_dw);
}

static bool csum_bitmap_resync = true;
module_param(csum_bitmap_resync, bool, 0644);
MODULE_PARM_DESC(csum_bitmap_resync,
		 "native csum: after a crash, resync only what the write-intent bitmap marks (N: the whole array, as modules of 2026-11-06/07 did; set N for the first start of an array that crashed under one of them)");

static bool raidkm_dcl_reb_transient(struct r5conf *conf);

/* An unclean start: the resync re-derives the CRCs over its scope, and the
 * bitmap holds (step 3) keep that scope covering every CRC the cache alone
 * held -- for the stores of writes on a healthy array.  A rebuild, reshape
 * or declustered move moves its own checkpoint (recovery_offset,
 * reshape_position) past stores no bitmap bit may cover yet, so a crash
 * during one resyncs the whole array, as before plan A; so does an array
 * last run by a module that took no holds (csum_bitmap_resync=N). */
static const char *raidkm_csum_nobitmap_why(struct r5conf *conf)
{
	struct mddev *mddev = conf->mddev;
	struct md_rdev *rdev;

	if (!csum_bitmap_resync)
		return "csum_bitmap_resync=N";
	if (mddev->reshape_position != MaxSector)
		return "reshape in progress";
	rdev_for_each(rdev, mddev)
		if (rdev->raid_disk >= 0 && !test_bit(Faulty, &rdev->flags) &&
		    !test_bit(In_sync, &rdev->flags))
			return "rebuild in progress";
	if (conf->dcl && raidkm_dcl_reb_transient(conf))
		return "declustered move in progress";
	return NULL;
}

static void raidkm_csum_epoch_run(struct r5conf *conf)
{
	struct mddev *mddev = conf->mddev;
	const char *why;

	if (!conf->csum || !conf->csum_disk || csum_test_no_hold)
		return;
	conf->csum_epoch = true;
	if (mddev->recovery_cp != MaxSector) {
		conf->csum_fullsync = true;
		/* md creates the bitmap after pers->run(): mddev->bitmap is
		 * NULL here, the superblock's bitmap location is known */
		why = raidkm_csum_nobitmap_why(conf);
		conf->csum_nobitmap = !!why;
		if (why && (mddev->bitmap_info.offset || mddev->bitmap_info.file))
			pr_info("md/raid:%s: native csum: unclean start, reads unverified until the resync completes; it ignores the bitmap (%s)\n",
				mdname(mddev), why);
		else
			pr_info("md/raid:%s: native csum: unclean start, reads unverified until the resync completes\n",
				mdname(mddev));
	}
}


/* Auto-size the region-page cache from the array geometry: enough pages to
 * cover EVERY member's whole CRC region (member_blocks/1022 per member --
 * that is data+parity blocks, ~1 page per 4 MiB of member capacity), clamped
 * to ~1.6% of RAM.  Full coverage means steady-state I/O never faults a
 * region page (the 2026-07-14 benchmark showed a cache just 32 pages short
 * costs random write ~15% in silent eviction churn).  Uses the geometry at
 * csum enable; a later --grow raises the need, so a grown array may want an
 * explicit raidkm_csum_cache_pages (the ceiling is soft -- being under it is
 * a performance, never a correctness, matter). */
static unsigned int raidkm_csum_auto_pages(struct r5conf *conf,
					   unsigned int nsh)
{
	struct mddev *mddev = conf->mddev;
	u64 blocks = mddev->dev_sectors >> RAID5_STRIPE_SHIFT(conf);
	/* page p of every member lives in shard p % nsh, and each shard has
	 * its own ceiling (total / nsh): the shard holding page 0 needs
	 * ceil(pages per member / nsh) per member.  Sized from the plain
	 * total, it came out a few pages short and every shard evicted. */
	u64 need = DIV_ROUND_UP_ULL(DIV_ROUND_UP_ULL(blocks,
						     RAIDKM_CSUM_PER_PAGE),
				    nsh) * nsh * mddev->raid_disks;
	u64 cap = totalram_pages() / 64;		/* ~1.6% of RAM */
	u64 pages = clamp_t(u64, need, 64, max_t(u64, cap, 64));

	pages = min_t(u64, pages, UINT_MAX);		/* fits the uint ceiling */

	if (need > pages)
		pr_warn("md/raid:%s: native csum cache auto-size clamped to %llu pages (%llu = full region coverage): cold blocks will fault region pages; set raidkm_csum_cache_pages to override\n",
			mdname(mddev), pages, need);
	else
		pr_info("md/raid:%s: native csum cache auto-sized to %llu pages (full region coverage, ~%llu MiB)\n",
			mdname(mddev), pages, pages >> 8);
	return pages;
}

static struct raidkm_csum_cache *raidkm_csum_cache_alloc(struct r5conf *conf)
{
	unsigned int nsh = raidkm_csum_shards;
	unsigned int total = raidkm_csum_cache_pages;
	unsigned int i, per;
	struct raidkm_csum_cache *c;

	if (!nsh) {					/* auto: one shard per cpu, capped */
		nsh = num_online_cpus();
		if (nsh > 16)
			nsh = 16;
	}
	if (nsh < 1)
		nsh = 1;
	if (nsh > 64)
		nsh = 64;
	if (!total)					/* 0 = auto (default) */
		total = raidkm_csum_auto_pages(conf, nsh);
	c = kzalloc(struct_size(c, shards, nsh), GFP_KERNEL);
	if (!c)
		return NULL;
	c->conf = conf;
	c->nr_shards = nsh;
	mutex_init(&c->drop_mutex);
	spin_lock_init(&c->drop_lock);
	spin_lock_init(&c->disc_lock);
	INIT_LIST_HEAD(&c->disc);
	atomic_set(&c->nr_disc, 0);
	atomic_set(&c->nr_clear, 0);
	init_waitqueue_head(&c->clear_wq);
	INIT_DELAYED_WORK(&c->epoch_dw, raidkm_csum_epoch_fn);
	INIT_DELAYED_WORK(&c->sync_dw, raidkm_csum_sync_fn);
	c->sync_last = jiffies - msecs_to_jiffies(RAIDKM_CSUM_SYNC_GAP_MS);
	mutex_init(&c->bmh_lock);
	xa_init(&c->bmh);
	INIT_WORK(&c->bmh_work, raidkm_csum_bmh_fn);
	/* split the total soft ceiling across shards (>=16 each so tiny caches work) */
	per = max(max(total, 64u) / nsh, 16u);
	for (i = 0; i < nsh; i++) {
		struct raidkm_csum_shard *s = &c->shards[i];

		s->cache = c;
		s->max = per;
		xa_init(&s->pages);
		xa_init(&s->pending);
		atomic_set(&s->pending_nr, 0);
		init_waitqueue_head(&s->pending_waitq);
		mutex_init(&s->lock);
		spin_lock_init(&s->qlock);
		INIT_LIST_HEAD(&s->lru);
		INIT_LIST_HEAD(&s->vstripes);
		INIT_WORK(&s->work, raidkm_csum_work_fn);
		s->bounce = alloc_page(GFP_KERNEL);
		if (!s->bounce)
			goto fail;
		s->wb = kvzalloc(sizeof(*s->wb), GFP_KERNEL);
		if (!s->wb)
			goto fail;
		init_completion(&s->wb->done);
	}
	/* max_active = nr_shards: every shard can verify/store in parallel, off the
	 * stripe path.  WQ_MEM_RECLAIM: it does region I/O under pressure. */
	c->wq = alloc_workqueue("raidkm_csum_%s",
				WQ_MEM_RECLAIM | WQ_UNBOUND, nsh, mdname(conf->mddev));
	if (!c->wq)
		goto fail;
	c->abio_wq = alloc_workqueue("raidkm_csum_ab_%s",
				     WQ_MEM_RECLAIM | WQ_UNBOUND, 0,
				     mdname(conf->mddev));
	if (!c->abio_wq)
		goto fail;
	return c;
fail:
	for (i = 0; i < nsh; i++) {
		if (c->shards[i].bounce)
			__free_page(c->shards[i].bounce);
		kvfree(c->shards[i].wb);
	}
	if (c->wq)
		destroy_workqueue(c->wq);
	kfree(c);
	return NULL;
}

/* Free the cache + workqueue + every resident page.  Called at free_conf. */
static void raidkm_csum_cache_free(struct r5conf *conf)
{
	struct raidkm_csum_cache *c = conf->csum;
	struct raidkm_csum_page *pg;
	unsigned long key;
	unsigned int i;

	if (!c)
		return;
	/* raid5_free closed the epoch (raidkm_csum_epoch_close); a run that
	 * failed never opened one */
	cancel_delayed_work_sync(&c->epoch_dw);
	cancel_delayed_work_sync(&c->sync_dw);
	cancel_work_sync(&c->bmh_work);
	/* raid5_free released every entry (raidkm_csum_epoch_close) */
	WARN_ON_ONCE(!xa_empty(&c->bmh));
	xa_destroy(&c->bmh);
	if (atomic64_read(&c->nr_evict))
		pr_info("md/raid:%s: native csum cache: %lld region page reads, %lld written back, %lld evicted, %lld epoch passes\n",
			mdname(conf->mddev),
			(long long)atomic64_read(&c->nr_fault),
			(long long)atomic64_read(&c->nr_wb),
			(long long)atomic64_read(&c->nr_evict),
			(long long)atomic64_read(&c->nr_pass));
	if (c->abio_wq)
		destroy_workqueue(c->abio_wq);		/* drains bypass verifies */
	if (c->wq)
		destroy_workqueue(c->wq);		/* drains pending work */
	rcu_barrier();			/* eviction's call_rcu page frees */
	for (i = 0; i < c->nr_shards; i++) {
		struct raidkm_csum_shard *s = &c->shards[i];

		xa_destroy(&s->pending);	/* values, nothing to free */
		xa_for_each(&s->pages, key, pg) {
			xa_erase(&s->pages, key);
			raidkm_csum_page_free(pg);
		}
		xa_destroy(&s->pages);
		if (s->bounce)
			__free_page(s->bounce);
		raidkm_csum_wb_free(s);
	}
	kfree(c);
	conf->csum = NULL;
}

static void ops_run_io(struct stripe_head *sh, struct stripe_head_state *s)
{
	struct r5conf *conf = sh->raid_conf;
	int i, disks = sh->disks;
	struct stripe_head *head_sh = sh;
	struct bio_list pending_bios = BIO_EMPTY_LIST;
	struct r5dev *dev;
	bool should_defer, defer_reads, hold_data;
	int sort_mode;

	might_sleep();

	if (log_stripe(sh, s) == 0)
		return;
	/* stash mode: parity first, data once the parity is on disk */
	hold_data = unlikely(conf->stash) && raidkm_stash_hold_data(sh);

	/*
	 * Deferred, stripe-sector-ordered submission (sysfs rk_bio_sort):
	 *
	 *   RK_BIO_SORT_WRITES  upstream's rule — writes only, so a foreground
	 *                       read never waits for a flush.  Measured on
	 *                       null_blk: a rebuild's spare writes go from 7.3
	 *                       to 74.9 KiB and the rebuild runs 13% faster,
	 *                       but healthy sequential writes lose 35%, since
	 *                       they were already merging at 127 KiB and only
	 *                       pay the extra latency.
	 *   RK_BIO_SORT_SYNC    order the resync/recovery stream ONLY, reads
	 *                       included: that stream has no foreground caller
	 *                       waiting on it, a whole window is in flight, and
	 *                       its order is what decides the request size the
	 *                       drive sees while rebuilding.  Foreground I/O
	 *                       keeps immediate submission.
	 */
	sort_mode = READ_ONCE(conf->batch_bio_dispatch);
	if (!conf->group_cnt)
		sort_mode = RK_BIO_SORT_OFF;
	else if (sort_mode == RK_BIO_SORT_SYNC &&
		 !test_bit(STRIPE_SYNCING, &head_sh->state))
		sort_mode = RK_BIO_SORT_OFF;
	should_defer = sort_mode != RK_BIO_SORT_OFF;
	defer_reads = sort_mode == RK_BIO_SORT_SYNC;

	for (i = disks; i--; ) {
		enum req_op op;
		blk_opf_t op_flags = 0;
		int replace_only = 0;
		struct bio *bi, *rbi;
		struct md_rdev *rdev, *rrdev = NULL;

		sh = head_sh;
		if (hold_data && !is_parity_disk(sh, i) &&
		    test_bit(R5_Wantwrite, &sh->dev[i].flags))
			continue;
		if (test_and_clear_bit(R5_Wantwrite, &sh->dev[i].flags)) {
			op = REQ_OP_WRITE;
			if (test_and_clear_bit(R5_WantFUA, &sh->dev[i].flags))
				op_flags = REQ_FUA;
			if (test_bit(R5_Discard, &sh->dev[i].flags))
				op = REQ_OP_DISCARD;
		} else if (test_and_clear_bit(R5_Wantread, &sh->dev[i].flags))
			op = REQ_OP_READ;
		else if (test_and_clear_bit(R5_WantReplace,
					    &sh->dev[i].flags)) {
			op = REQ_OP_WRITE;
			replace_only = 1;
		} else
			continue;
		if (test_and_clear_bit(R5_SyncIO, &sh->dev[i].flags))
			op_flags |= REQ_SYNC;

again:
		dev = &sh->dev[i];
		bi = &dev->req;
		rbi = &dev->rreq; /* For writing to replacement */

		/*
		 * Native checksum: CRC the block we are about to write.  The
		 * write bio is built over dev->page (below), which holds the
		 * final content for every write form -- full-stripe RCW,
		 * sub-stripe RMW (new data, after prexor/biodrain), skip_copy
		 * O_DIRECT (dev->page aliases the user page), WantReplace
		 * rebuild, and heal-rewrites -- so the stored CRC matches the
		 * on-disk bytes by construction.  Covers data + parity (both set
		 * R5_Wantwrite -> REQ_OP_WRITE); REQ_OP_DISCARD carries no data
		 * so op != REQ_OP_WRITE skips it.  Batch path: the `again:` loop
		 * (below) advances sh per batched stripe, so each stores under
		 * its own sh->sector.  The crc is computed inline (cheap CPU, no
		 * sleep); the store lands in the resident region page right here
		 * (a few ns; makes the cache authoritative immediately, so reads
		 * verify inline) or parks in the shard's pending xarray on a
		 * miss -- ops_run_io is the md-thread stripe path and must not
		 * FAULT the region cache (that would strand stripes).
		 *
		 * Declustered: the store is keyed by the PHYSICAL disk the
		 * write lands on (the write map, mark-independent and stable
		 * per row) -- slot i would collide across the ngroups stripes
		 * that share this sh->sector, and the CRC must live with the
		 * bytes so redirected reads verify against the disk they hit.
		 */
		{
			/* declustered D1: slot i lives on pdisk, not disk i;
			 * writes follow the Phase-3 spare redirect */
			int pd = raidkm_sh_pdisk_rw(conf, sh, i,
						    op_is_write(op));

			if (conf->csum && op == REQ_OP_WRITE)
				raidkm_csum_store(conf, pd,
					raidkm_csum_blkidx(conf, sh->sector),
					raidkm_block_crc(conf, dev->page,
							 dev->offset));

			rdev = conf->disks[pd].rdev;
			rrdev = conf->disks[pd].replacement;
		}
		if (op_is_write(op)) {
			if (replace_only)
				rdev = NULL;
			if (rdev == rrdev)
				/* We raced and saw duplicates */
				rrdev = NULL;
		} else {
			if (test_bit(R5_ReadRepl, &head_sh->dev[i].flags) && rrdev)
				rdev = rrdev;
			rrdev = NULL;
		}

		if (rdev && test_bit(Faulty, &rdev->flags))
			rdev = NULL;
		if (rdev)
			atomic_inc(&rdev->nr_pending);
		if (rrdev && test_bit(Faulty, &rrdev->flags))
			rrdev = NULL;
		if (rrdev)
			atomic_inc(&rrdev->nr_pending);

		/* We have already checked bad blocks for reads.  Now
		 * need to check for writes.  We never accept write errors
		 * on the replacement, so we don't to check rrdev.
		 */
		while (op_is_write(op) && rdev &&
		       test_bit(WriteErrorSeen, &rdev->flags)) {
			int bad = rk_has_badblock(rdev, sh->sector,
						  RAID5_STRIPE_SECTORS(conf));
			if (!bad)
				break;

			if (bad < 0) {
				set_bit(BlockedBadBlocks, &rdev->flags);
				if (!conf->mddev->external &&
				    conf->mddev->sb_flags) {
					/* It is very unlikely, but we might
					 * still need to write out the
					 * bad block log - better give it
					 * a chance*/
					md_check_recovery(conf->mddev);
				}
				/*
				 * Because md_wait_for_blocked_rdev
				 * will dec nr_pending, we must
				 * increment it first.
				 */
				atomic_inc(&rdev->nr_pending);
				md_wait_for_blocked_rdev(rdev, conf->mddev);
			} else {
				/* Acknowledged bad block - skip the write */
				rdev_dec_pending(rdev, conf->mddev);
				rdev = NULL;
			}
		}

		if (rdev) {
			if (s->syncing || s->expanding || s->expanded
			    || s->replacing)
				md_sync_acct(rdev->bdev, RAID5_STRIPE_SECTORS(conf));

			set_bit(STRIPE_IO_STARTED, &sh->state);

			bio_init(bi, rdev->bdev, &dev->vec, 1, op | op_flags);
			bi->bi_end_io = op_is_write(op)
				? raid5_end_write_request
				: raid5_end_read_request;
			bi->bi_private = sh;
			if (op_is_write(op))
				raidkm_row_wget(conf, sh);

			pr_debug("%s: for %llu schedule op %d on disc %d\n",
				__func__, (unsigned long long)sh->sector,
				bi->bi_opf, i);
			atomic_inc(&sh->count);
			if (sh != head_sh)
				atomic_inc(&head_sh->count);
			if (use_new_offset(conf, sh))
				bi->bi_iter.bi_sector = (sh->sector
						 + rdev->new_data_offset);
			else
				bi->bi_iter.bi_sector = (sh->sector
						 + rdev->data_offset);
			if (test_bit(R5_ReadNoMerge, &head_sh->dev[i].flags))
				bi->bi_opf |= REQ_NOMERGE;

			if (test_bit(R5_SkipCopy, &sh->dev[i].flags))
				WARN_ON(test_bit(R5_UPTODATE, &sh->dev[i].flags));

			if (!op_is_write(op) &&
			    test_bit(R5_InJournal, &sh->dev[i].flags))
				/*
				 * issuing read for a page in journal, this
				 * must be preparing for prexor in rmw; read
				 * the data into orig_page
				 */
				sh->dev[i].vec.bv_page = sh->dev[i].orig_page;
			else
				sh->dev[i].vec.bv_page = sh->dev[i].page;
			bi->bi_vcnt = 1;
			bi->bi_io_vec[0].bv_len = RAID5_STRIPE_SIZE(conf);
			bi->bi_io_vec[0].bv_offset = sh->dev[i].offset;
			bi->bi_iter.bi_size = RAID5_STRIPE_SIZE(conf);
			/*
			 * If this is discard request, set bi_vcnt 0. We don't
			 * want to confuse SCSI because SCSI will replace payload
			 */
			if (op == REQ_OP_DISCARD)
				bi->bi_vcnt = 0;
			if (rrdev)
				set_bit(R5_DOUBLE_LOCKED, &sh->dev[i].flags);

			mddev_trace_remap(conf->mddev, bi, sh->dev[i].sector);
			if (should_defer && (op_is_write(op) || defer_reads))
				bio_list_add(&pending_bios, bi);
			else
				submit_bio_noacct(bi);
		}
		if (rrdev) {
			if (s->syncing || s->expanding || s->expanded
			    || s->replacing)
				md_sync_acct(rrdev->bdev, RAID5_STRIPE_SECTORS(conf));

			set_bit(STRIPE_IO_STARTED, &sh->state);

			bio_init(rbi, rrdev->bdev, &dev->rvec, 1, op | op_flags);
			BUG_ON(!op_is_write(op));
			rbi->bi_end_io = raid5_end_write_request;
			rbi->bi_private = sh;
			raidkm_row_wget(conf, sh);

			pr_debug("%s: for %llu schedule op %d on "
				 "replacement disc %d\n",
				__func__, (unsigned long long)sh->sector,
				rbi->bi_opf, i);
			atomic_inc(&sh->count);
			if (sh != head_sh)
				atomic_inc(&head_sh->count);
			if (use_new_offset(conf, sh))
				rbi->bi_iter.bi_sector = (sh->sector
						  + rrdev->new_data_offset);
			else
				rbi->bi_iter.bi_sector = (sh->sector
						  + rrdev->data_offset);
			if (test_bit(R5_SkipCopy, &sh->dev[i].flags))
				WARN_ON(test_bit(R5_UPTODATE, &sh->dev[i].flags));
			sh->dev[i].rvec.bv_page = sh->dev[i].page;
			rbi->bi_vcnt = 1;
			rbi->bi_io_vec[0].bv_len = RAID5_STRIPE_SIZE(conf);
			rbi->bi_io_vec[0].bv_offset = sh->dev[i].offset;
			rbi->bi_iter.bi_size = RAID5_STRIPE_SIZE(conf);
			/*
			 * If this is discard request, set bi_vcnt 0. We don't
			 * want to confuse SCSI because SCSI will replace payload
			 */
			if (op == REQ_OP_DISCARD)
				rbi->bi_vcnt = 0;
			mddev_trace_remap(conf->mddev, rbi, sh->dev[i].sector);
			if (should_defer && (op_is_write(op) || defer_reads))
				bio_list_add(&pending_bios, rbi);
			else
				submit_bio_noacct(rbi);
		}
		if (!rdev && !rrdev) {
			if (op_is_write(op))
				set_bit(STRIPE_DEGRADED, &sh->state);
			/* stash mode: a block of the record that is not
			 * written (its member is gone) is done with */
			if (op_is_write(op) && unlikely(conf->stash) &&
			    test_and_clear_bit(R5_StashRec,
					       &sh->dev[i].flags) &&
			    sh->stash_st)
				atomic_dec(&sh->stash_st->wpending);
			pr_debug("skip op %d on disc %d for sector %llu\n",
				bi->bi_opf, i, (unsigned long long)sh->sector);
			clear_bit(R5_LOCKED, &sh->dev[i].flags);
			set_bit(STRIPE_HANDLE, &sh->state);
		}

		if (!head_sh->batch_head)
			continue;
		sh = list_first_entry(&sh->batch_list, struct stripe_head,
				      batch_list);
		if (sh != head_sh)
			goto again;
	}

	raidkm_row_wguard_drop(conf, head_sh);

	if (should_defer && !bio_list_empty(&pending_bios))
		defer_issue_bios(conf, head_sh->sector, &pending_bios);
}

static struct dma_async_tx_descriptor *
async_copy_data(int frombio, struct bio *bio, struct page **page,
	unsigned int poff, sector_t sector, struct dma_async_tx_descriptor *tx,
	struct stripe_head *sh, int no_skipcopy)
{
	struct bio_vec bvl;
	struct bvec_iter iter;
	struct page *bio_page;
	int page_offset;
	struct async_submit_ctl submit;
	enum async_tx_flags flags = 0;
	struct r5conf *conf = sh->raid_conf;

	if (bio->bi_iter.bi_sector >= sector)
		page_offset = (signed)(bio->bi_iter.bi_sector - sector) * 512;
	else
		page_offset = (signed)(sector - bio->bi_iter.bi_sector) * -512;

	if (frombio)
		flags |= ASYNC_TX_FENCE;
	init_async_submit(&submit, flags, tx, NULL, NULL, NULL);

	bio_for_each_segment(bvl, bio, iter) {
		int len = bvl.bv_len;
		int clen;
		int b_offset = 0;

		if (page_offset < 0) {
			b_offset = -page_offset;
			page_offset += b_offset;
			len -= b_offset;
		}

		if (len > 0 && page_offset + len > RAID5_STRIPE_SIZE(conf))
			clen = RAID5_STRIPE_SIZE(conf) - page_offset;
		else
			clen = len;

		if (clen > 0) {
			b_offset += bvl.bv_offset;
			bio_page = bvl.bv_page;
			if (frombio) {
				if (conf->skip_copy &&
				    b_offset == 0 && page_offset == 0 &&
				    clen == RAID5_STRIPE_SIZE(conf) &&
				    !no_skipcopy)
					*page = bio_page;
				else
					tx = async_memcpy(*page, bio_page, page_offset + poff,
						  b_offset, clen, &submit);
			} else
				tx = async_memcpy(bio_page, *page, b_offset,
						  page_offset + poff, clen, &submit);
		}
		/* chain the operations */
		submit.depend_tx = tx;

		if (clen < len) /* hit end of page */
			break;
		page_offset +=  len;
	}

	return tx;
}

static void ops_complete_biofill(void *stripe_head_ref)
{
	struct stripe_head *sh = stripe_head_ref;
	int i;
	struct r5conf *conf = sh->raid_conf;

	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	/* clear completed biofills */
	for (i = sh->disks; i--; ) {
		struct r5dev *dev = &sh->dev[i];

		/* acknowledge completion of a biofill operation */
		/* and check if we need to reply to a read request,
		 * new R5_Wantfill requests are held off until
		 * !STRIPE_BIOFILL_RUN
		 */
		if (test_and_clear_bit(R5_Wantfill, &dev->flags)) {
			struct bio *rbi, *rbi2;

			BUG_ON(!dev->read);
			rbi = dev->read;
			dev->read = NULL;
			while (rbi && rbi->bi_iter.bi_sector <
				dev->sector + RAID5_STRIPE_SECTORS(conf)) {
				rbi2 = r5_next_bio(conf, rbi, dev->sector);
				bio_endio(rbi);
				rbi = rbi2;
			}
		}
	}
	clear_bit(STRIPE_BIOFILL_RUN, &sh->state);

	set_bit(STRIPE_HANDLE, &sh->state);
	raid5_release_stripe(sh);
}

static void ops_run_biofill(struct stripe_head *sh)
{
	struct dma_async_tx_descriptor *tx = NULL;
	struct async_submit_ctl submit;
	int i;
	struct r5conf *conf = sh->raid_conf;

	BUG_ON(sh->batch_head);
	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	for (i = sh->disks; i--; ) {
		struct r5dev *dev = &sh->dev[i];
		if (test_bit(R5_Wantfill, &dev->flags)) {
			struct bio *rbi;
			spin_lock_irq(&sh->stripe_lock);
			dev->read = rbi = dev->toread;
			dev->toread = NULL;
			spin_unlock_irq(&sh->stripe_lock);
			while (rbi && rbi->bi_iter.bi_sector <
				dev->sector + RAID5_STRIPE_SECTORS(conf)) {
				tx = async_copy_data(0, rbi, &dev->page,
						     dev->offset,
						     dev->sector, tx, sh, 0);
				rbi = r5_next_bio(conf, rbi, dev->sector);
			}
		}
	}

	atomic_inc(&sh->count);
	init_async_submit(&submit, ASYNC_TX_ACK, tx, ops_complete_biofill, sh, NULL);
	async_trigger_callback(&submit);
}

static void mark_target_uptodate(struct stripe_head *sh, int target)
{
	struct r5dev *tgt;

	if (target < 0)
		return;

	tgt = &sh->dev[target];
	set_bit(R5_UPTODATE, &tgt->flags);
	BUG_ON(!test_bit(R5_Wantcompute, &tgt->flags));
	clear_bit(R5_Wantcompute, &tgt->flags);
}

static void ops_complete_compute(void *stripe_head_ref)
{
	struct stripe_head *sh = stripe_head_ref;

	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	/* mark the computed target(s) as uptodate */
	mark_target_uptodate(sh, sh->ops.target);
	mark_target_uptodate(sh, sh->ops.target2);

	clear_bit(STRIPE_COMPUTE_RUN, &sh->state);
	if (sh->check_state == check_state_compute_run)
		sh->check_state = check_state_compute_result;
	set_bit(STRIPE_HANDLE, &sh->state);
	raid5_release_stripe(sh);
}

/* return a pointer to the address conversion region of the scribble buffer */
static struct page **to_addr_page(struct raid5_percpu *percpu, int i)
{
	return percpu->scribble + i * percpu->scribble_obj_size;
}

/* return a pointer to the address conversion region of the scribble buffer */
static addr_conv_t *to_addr_conv(struct stripe_head *sh,
				 struct raid5_percpu *percpu, int i)
{
	return (void *) (to_addr_page(percpu, i) + sh->disks + 2);
}

/*
 * Return a pointer to record offset address.
 */
static unsigned int *
to_addr_offs(struct stripe_head *sh, struct raid5_percpu *percpu)
{
	return (unsigned int *) (to_addr_conv(sh, percpu, 0) + sh->disks + 2);
}

static struct dma_async_tx_descriptor *
ops_run_compute5(struct stripe_head *sh, struct raid5_percpu *percpu)
{
	int disks = sh->disks;
	struct page **xor_srcs = to_addr_page(percpu, 0);
	unsigned int *off_srcs = to_addr_offs(sh, percpu);
	int target = sh->ops.target;
	struct r5dev *tgt = &sh->dev[target];
	struct page *xor_dest = tgt->page;
	unsigned int off_dest = tgt->offset;
	int count = 0;
	struct dma_async_tx_descriptor *tx;
	struct async_submit_ctl submit;
	int i;

	BUG_ON(sh->batch_head);

	pr_debug("%s: stripe %llu block: %d\n",
		__func__, (unsigned long long)sh->sector, target);
	BUG_ON(!test_bit(R5_Wantcompute, &tgt->flags));

	for (i = disks; i--; ) {
		if (i != target) {
			off_srcs[count] = sh->dev[i].offset;
			xor_srcs[count++] = sh->dev[i].page;
		}
	}

	atomic_inc(&sh->count);

	init_async_submit(&submit, ASYNC_TX_FENCE|ASYNC_TX_XOR_ZERO_DST, NULL,
			  ops_complete_compute, sh, to_addr_conv(sh, percpu, 0));
	if (unlikely(count == 1))
		tx = async_memcpy(xor_dest, xor_srcs[0], off_dest, off_srcs[0],
				RAID5_STRIPE_SIZE(sh->raid_conf), &submit);
	else
		tx = async_xor_offs(xor_dest, off_dest, xor_srcs, off_srcs, count,
				RAID5_STRIPE_SIZE(sh->raid_conf), &submit);

	return tx;
}

/*
 * Does this stripe encode, update and scrub its parity with ISA-L rather than
 * raid6's P+Q routines?  Always at m > 2.  At m == 2 when the stripe holds
 * fewer than 2 data blocks: a declustered group of width m + 1 (k == 1),
 * which raid6 cannot take -- async_syndrome_val BUG()s below 4 disks and
 * gen_syndrome's unrolled loops read before ptrs[0] (raidkm_row_encode()
 * makes the same choice).  ISA-L's m == 2 matrix is raid6's (P = XOR,
 * Q = sum 2^d D_d), so the parity bytes are the same either way.  The scrub
 * pair ops_run_check_pq / handle_parity_checks6 must agree on this.
 */
static inline bool raidkm_sh_isal(struct r5conf *conf, struct stripe_head *sh)
{
	return conf->m > 2 || sh->disks - raidkm_sh_m(sh) < 2;
}

/* set_syndrome_sources - populate source buffers for gen_syndrome
 * @srcs - (struct page *) array of size sh->disks
 * @offs - (unsigned int) array of offset for each page
 * @sh - stripe_head to parse
 *
 * Populates srcs in proper layout order for the stripe and returns the
 * 'count' of sources to be used in a call to async_gen_syndrome.  The P
 * destination buffer is recorded in srcs[count] and the Q destination
 * is recorded in srcs[count+1]].
 */
static int set_syndrome_sources(struct page **srcs,
				unsigned int *offs,
				struct stripe_head *sh,
				int srctype)
{
	struct r5conf *conf = sh->raid_conf;
	int disks = sh->disks;
	int syndrome_disks = sh->ddf_layout ? disks : (disks - 2);
	int d0_idx = raid6_d0(sh);
	int count;
	int i;

	/*
	 * raid_km redesign: emit the sources in LOGICAL order — data index d
	 * at srcs[d], parity index p at srcs[k+p] — reading each from its
	 * physical slot via raidkm_data_slot()/raidkm_parity_slot().  Every
	 * m>2 consumer (isal_gen_syndrome_m, isal_update_syndrome_m,
	 * ops_run_check_pq) walks srcs[] in logical order, so this one mapping
	 * makes them all layout-agnostic; for PARITY_N the slot equals the
	 * index and this reduces to the original tail-parity placement.  Skip
	 * the raid6 helpers (raid6_d0/raid6_idx_to_slot) which only know the
	 * two-parity rotation.  Returns k (data count).
	 */
	if (is_raidkm(conf)) {
		int m = raidkm_sh_m(sh);
		int k = disks - m;
		int p, d;
		for (i = 0; i < disks; i++)
			srcs[i] = NULL;
		for (d = 0; d < k; d++) {
			int slot = raidkm_data_slot(sh, d);
			struct r5dev *dev = &sh->dev[slot];
			if ((srctype == SYNDROME_SRC_ALL) ||
			    (srctype == SYNDROME_SRC_WANT_DRAIN &&
			     (test_bit(R5_Wantdrain, &dev->flags) ||
			      test_bit(R5_InJournal, &dev->flags))) ||
			    (srctype == SYNDROME_SRC_WRITTEN &&
			     (dev->written ||
			      test_bit(R5_InJournal, &dev->flags)))) {
				if (test_bit(R5_InJournal, &dev->flags))
					srcs[d] = dev->orig_page;
				else
					srcs[d] = dev->page;
				offs[d] = dev->offset;
			}
		}
		for (p = 0; p < m; p++) {
			int slot = raidkm_parity_slot(sh, p);
			srcs[k + p] = sh->dev[slot].page;
			offs[k + p] = sh->dev[slot].offset;
		}
		return k;
	}

	for (i = 0; i < disks; i++)
		srcs[i] = NULL;

	count = 0;
	i = d0_idx;
	do {
		int slot = raid6_idx_to_slot(i, sh, &count, syndrome_disks);
		struct r5dev *dev = &sh->dev[i];

		if (i == sh->qd_idx || i == sh->pd_idx ||
		    (srctype == SYNDROME_SRC_ALL) ||
		    (srctype == SYNDROME_SRC_WANT_DRAIN &&
		     (test_bit(R5_Wantdrain, &dev->flags) ||
		      test_bit(R5_InJournal, &dev->flags))) ||
		    (srctype == SYNDROME_SRC_WRITTEN &&
		     (dev->written ||
		      test_bit(R5_InJournal, &dev->flags)))) {
			if (test_bit(R5_InJournal, &dev->flags))
				srcs[slot] = sh->dev[i].orig_page;
			else
				srcs[slot] = sh->dev[i].page;
			/*
			 * For R5_InJournal, PAGE_SIZE must be 4KB and will
			 * not shared page. In that case, dev[i].offset
			 * is 0.
			 */
			offs[slot] = sh->dev[i].offset;
		}
		i = raid6_next_disk(i, disks);
	} while (i != d0_idx);

	return syndrome_disks;
}

/*
 * raid_km redesign: generic Reed-Solomon reconstruction for raidkm (any m).
 * Reconstructs every slot flagged R5_Wantcompute from the k surviving
 * uptodate slots via gf_invert_matrix — the in-kernel twin of the userspace
 * EC verifier's decode.  Handles 1..m missing slots in one pass and respects
 * the fixed PARITY_N layout, unlike ops_run_compute6_{1,2} (P+Q only, <=2
 * targets, rotating-layout slot math).
 *
 * Synchronous, like ops_run_reconstruct6's m > 2 path; returns NULL.
 * ec_encode_data_* / *_gfni self-wrap kernel_fpu — do NOT wrap here.
 */
/*
 * Per-cpu scratch for the synchronous decode in ops_run_compute_km, kept off
 * the kernel stack: at RAIDKM_MAX_STRIPE_DISKS=32 these arrays total ~3 KiB,
 * which pushed the stack frame past the 2 KiB warning limit.  Allocated once
 * per cpu in alloc_scratch_buffer(); safe to share per-cpu because
 * ops_run_compute_km runs under conf->percpu->lock (no concurrent use per cpu).
 */
struct raidkm_decode_scratch {
	unsigned char b[RAIDKM_MAX_STRIPE_DISKS * RAIDKM_MAX_STRIPE_DISKS];
	unsigned char inv[RAIDKM_MAX_STRIPE_DISKS * RAIDKM_MAX_STRIPE_DISKS];
	unsigned char row1[RAIDKM_MAX_STRIPE_DISKS];		/* one decode row */
	unsigned char dtbls1[RAIDKM_MAX_STRIPE_DISKS * 32];	/* one-row table */
	int srcsl[RAIDKM_MAX_STRIPE_DISKS];			/* survivor slot list */
	unsigned char *src[RAIDKM_MAX_STRIPE_DISKS];		/* survivor data ptrs */
	void *pw[RAIDKM_MAX_STRIPE_DISKS + 2];	/* raidkm_decode_q() work ptrs */
};

/*
 * Fast decode paths.  A decode or re-encode row whose coefficients are all
 * 0 or 1 is a plain XOR of the sources with coefficient 1, so it needs no
 * GF(2^8) multiply.  With the Vandermonde generator (m <= 3, which includes
 * m == 2) the first parity row is all ones (P is the XOR of the data), so the
 * common single-failure cases are such rows:
 *   - a lost data block, decoded from the other k - 1 data blocks and P;
 *   - a lost P, re-encoded from the k data blocks.
 * The kernel's xor_blocks() does these with SSE/AVX2/NEON on any CPU.  The GF
 * path would instead run ISA-L's scalar ec_encode_data_base on CPUs without
 * GFNI (the patent-cleared ISA-L has no PSHUFB kernels), which costs several
 * times more CPU.
 *
 * At m == 2 the remaining single-failure row is a lost Q re-encoded from the
 * data: raidkm_decode_q() runs it through raid6's gen_syndrome, the shift and
 * conditional-XOR (MULTBY2) SIMD loop raidkm already encodes m == 2 parity
 * with — no table lookup.  So a single member lost at m == 2 rebuilds with no
 * GF table math at all.  Other rows (a lost R at m == 3, two lost blocks, any
 * Cauchy row at m >= 4) keep the GF path.  Results are identical by
 * construction.
 *
 * raidkm_ec_row() is the one single-row decode / re-encode every site uses
 * (stripe-cache decode and parity re-encode, row decode, the stripe-cache
 * rebuild's parity re-encode, the m > 2 scrub, the reshape band decode), so
 * all of them take the fast paths.  The multi-row write-path encodes do not:
 * at m == 2 they already run raid6's gen_syndrome.
 *
 * fast_decode: -1 (default) uses the fast paths only on CPUs without GFNI,
 * where they save the most; with GFNI the GF kernels already run near memory
 * speed and are left as they were.  1 uses them on every CPU (tests, A/B),
 * 0 never (A/B and escape hatch).  The decode_xor/decode_syndrome/decode_gf
 * counters (4 KiB blocks done each way, summed over CPUs) let tests check
 * which path ran.
 */
static int raidkm_fast_decode_mode = -1;
module_param_named(fast_decode, raidkm_fast_decode_mode, int, 0644);
MODULE_PARM_DESC(fast_decode,
		 "XOR / raid6-syndrome decode where the coefficients allow: -1 = only on CPUs without GFNI (default), 0 = never, 1 = always");

/* 4 KiB blocks done each way, per CPU; read as module parameters */
static DEFINE_PER_CPU(u64, raidkm_decode_xor_cnt);
static DEFINE_PER_CPU(u64, raidkm_decode_syn_cnt);
static DEFINE_PER_CPU(u64, raidkm_decode_gf_cnt);

static u64 raidkm_decode_cnt_sum(u64 __percpu *cnt)
{
	u64 sum = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		sum += *per_cpu_ptr(cnt, cpu);
	return sum;
}

/* read-only counters; a value given at module load is refused, not used
 * (parse_one() calls ->set without checking it) */
static int raidkm_decode_cnt_set(const char *val, const struct kernel_param *kp)
{
	return -EPERM;
}

#define RAIDKM_DECODE_CNT_PARAM(name, cnt, desc)				\
static int raidkm_##name##_get(char *buf, const struct kernel_param *kp)	\
{										\
	return sysfs_emit(buf, "%llu\n", raidkm_decode_cnt_sum(&cnt));		\
}										\
static const struct kernel_param_ops raidkm_##name##_ops = {			\
	.set = raidkm_decode_cnt_set,						\
	.get = raidkm_##name##_get,						\
};										\
module_param_cb(name, &raidkm_##name##_ops, NULL, 0444);			\
MODULE_PARM_DESC(name, desc)

RAIDKM_DECODE_CNT_PARAM(decode_xor, raidkm_decode_xor_cnt,
			"4 KiB blocks decoded or re-encoded with plain XOR");
RAIDKM_DECODE_CNT_PARAM(decode_syndrome, raidkm_decode_syn_cnt,
			"4 KiB blocks of m=2 parity re-encoded with raid6 gen_syndrome");
RAIDKM_DECODE_CNT_PARAM(decode_gf, raidkm_decode_gf_cnt,
			"4 KiB blocks decoded or re-encoded with GF(2^8) tables");

static inline void raidkm_decode_count(u64 __percpu *cnt, size_t len)
{
	this_cpu_add(*cnt, DIV_ROUND_UP(len, 4096));
}

static bool raidkm_fast_decode_on(void)
{
	int mode = READ_ONCE(raidkm_fast_decode_mode);

	return mode > 0 ||
	       (mode < 0 && !isal_have_gfni() && !isal_have_avx512_gfni());
}

/*
 * dst = XOR of src[j] over the j with row[j] == 1, if every row[j] is 0 or 1.
 * Returns false, leaving dst alone, when the row needs GF math, when no
 * coefficient is 1, when the fast paths are off, or when len (0 included) or
 * an address does not suit xor_blocks() (x86 AVX: 512-byte lines, aligned
 * loads).
 * dst must not be one of the sources.
 */
static bool raidkm_decode_xor(const unsigned char *row, int k,
			      unsigned char **src, unsigned char *dst,
			      size_t len)
{
	void *xs[MAX_XOR_BLOCKS];
	unsigned long align = (unsigned long)dst | len;
	int j, first = -1, n = 0;

	if (!len || len > UINT_MAX || !raidkm_fast_decode_on())
		return false;
	for (j = 0; j < k; j++) {
		if (row[j] > 1)
			return false;
		if (row[j]) {
			if (first < 0)
				first = j;
			align |= (unsigned long)src[j];
		}
	}
	if (first < 0 || (align & 63) || (len & 511))
		return false;

	memcpy(dst, src[first], len);
	for (j = first + 1; j < k; j++) {
		if (!row[j])
			continue;
		xs[n++] = src[j];
		if (n == MAX_XOR_BLOCKS) {
			xor_blocks(n, len, dst, xs);
			n = 0;
		}
	}
	if (n)
		xor_blocks(n, len, dst, xs);
	raidkm_decode_count(&raidkm_decode_xor_cnt, len);
	return true;
}

/*
 * gen_syndrome's preconditions: at least 2 data blocks (raid6 wants 4 disks;
 * its singly-unrolled kernels read ptrs[-1] at 3 — reachable on a declustered
 * group of width m + 1, k == 1, as raidkm_row_encode() notes), 64-byte aligned
 * buffers, 512-byte multiples.
 */
static bool raidkm_syndrome_ok(int k, unsigned char **src,
			       unsigned long addrs, size_t len)
{
	int j;

	if (k < 2)
		return false;
	for (j = 0; j < k; j++)
		addrs |= (unsigned long)src[j];
	return !(addrs & 63) && len && !(len & 511);
}

/*
 * m == 2 only: P and Q of the k data blocks src[] into pdst and qdst with one
 * raid6 gen_syndrome pass (MULTBY2, no table lookup) — both parities lost.
 * @pw has room for k + 2 pointers.  Returns false, writing nothing, when the
 * fast paths are off or a length or address does not suit the SIMD loops.
 */
static bool raidkm_encode_pq2(int k, unsigned char **src, unsigned char *pdst,
			      unsigned char *qdst, size_t len, void **pw)
{
	int j;

	if (!raidkm_fast_decode_on() ||
	    !raidkm_syndrome_ok(k, src, (unsigned long)pdst |
				(unsigned long)qdst, len))
		return false;
	for (j = 0; j < k; j++)
		pw[j] = src[j];
	pw[k] = pdst;
	pw[k + 1] = qdst;
	raid6_call.gen_syndrome(k + 2, len, pw);
	raidkm_decode_count(&raidkm_decode_syn_cnt, 2 * len);
	return true;
}

/*
 * m == 2 only: dst = Q of the k data blocks src[], through raid6's
 * gen_syndrome.  gen_syndrome also writes P, which goes to @scratch
 * (@scratch_len bytes at a time); a NULL @scratch means allocate one here, up
 * to 64 KiB (so a chunk-sized row takes a few passes, not one per page).
 * @pw has room for k + 2 pointers.  Returns false, leaving dst alone, when
 * the fast paths are off, no scratch could be had, or a length or address
 * does not suit the SIMD loops.
 */
static bool raidkm_decode_q(int k, unsigned char **src, unsigned char *dst,
			    size_t len, unsigned char *scratch,
			    size_t scratch_len, void **pw)
{
	struct page *page = NULL;
	unsigned int order = 0;
	size_t off, piece;
	int j;

	if (!raidkm_fast_decode_on() ||
	    !raidkm_syndrome_ok(k, src, (unsigned long)dst, len))
		return false;
	if (!scratch) {
		order = min_t(unsigned int, get_order(len), get_order(SZ_64K));
		page = alloc_pages(GFP_NOIO | __GFP_NOWARN | __GFP_NORETRY,
				   order);
		if (!page && order) {
			order = 0;
			page = alloc_page(GFP_NOIO | __GFP_NOWARN);
		}
		if (!page)
			return false;
		scratch = page_address(page);
		scratch_len = PAGE_SIZE << order;
	}
	if (((unsigned long)scratch | scratch_len) & 511) {
		if (page)
			__free_pages(page, order);
		return false;
	}

	for (off = 0; off < len; off += piece) {
		piece = min(scratch_len, len - off);
		for (j = 0; j < k; j++)
			pw[j] = src[j] + off;
		pw[k] = scratch;
		pw[k + 1] = dst + off;
		raid6_call.gen_syndrome(k + 2, piece, pw);
	}
	if (page)
		__free_pages(page, order);
	raidkm_decode_count(&raidkm_decode_syn_cnt, len);
	return true;
}

/*
 * raidkm_ec_row - the single-row decode / re-encode every site uses:
 * dst = the GF(2^8) dot product of one coefficient row with k sources.
 *   @row            the k raw coefficients
 *   @g_gfni/@g_base the row's precomputed ISA-L tables, or NULL to build them
 *                   from @row into @tbuf (k * 32 bytes)
 *   @q2             the row is Q of an m == 2 array and @src are its k data
 *                   blocks in order (the gen_syndrome path may take it)
 *   @scratch/@scratch_len  P scratch for that path, or NULL to allocate
 *   @pw             k + 2 work pointers for that path
 * Tries the plain XOR, then (q2) gen_syndrome, then the GF tables: GFNI when
 * the CPU has it, else ISA-L's scalar base code.  dst must not be a source.
 */
static void raidkm_ec_row(const unsigned char *row, int k,
			  unsigned char **src, unsigned char *dst, size_t len,
			  const unsigned char *g_gfni,
			  const unsigned char *g_base, unsigned char *tbuf,
			  bool q2, unsigned char *scratch, size_t scratch_len,
			  void **pw)
{
	unsigned char *d1[1] = { dst };

	if (raidkm_decode_xor(row, k, src, dst, len))
		return;
	if (q2 && pw &&
	    raidkm_decode_q(k, src, dst, len, scratch, scratch_len, pw))
		return;
	raidkm_decode_count(&raidkm_decode_gf_cnt, len);
	if (isal_have_avx512_gfni() || isal_have_gfni()) {
		if (!g_gfni) {
			ec_init_tables_gfni(k, 1, (unsigned char *)row, tbuf);
			g_gfni = tbuf;
		}
		if (isal_have_avx512_gfni())
			ec_encode_data_avx512_gfni(len, k, 1,
				(unsigned char *)g_gfni, src, d1);
		else
			ec_encode_data_avx2_gfni(len, k, 1,
				(unsigned char *)g_gfni, src, d1);
	} else {
		if (!g_base) {
			ec_init_tables_base(k, 1, (unsigned char *)row, tbuf);
			g_base = tbuf;
		}
		ec_encode_data_base(len, k, 1, (unsigned char *)g_base, src, d1);
	}
}

static struct dma_async_tx_descriptor *
ops_run_compute_km(struct stripe_head *sh, struct raid5_percpu *percpu,
		   unsigned long *ops_request)
{
	struct r5conf *conf = sh->raid_conf;
	int disks = sh->disks, m = raidkm_sh_m(sh), k = disks - m;
	size_t bytes = RAID5_STRIPE_SIZE(conf);
	int miss[RAIDKM_MAX_M], nmiss = 0;
	int nsrc = 0;
	struct raidkm_decode_scratch *ks = percpu->km_decode;
	unsigned char *b = NULL, *inv = NULL, *row1 = NULL, *dtbls1 = NULL;
	int *srcsl = NULL;
	unsigned char **src = NULL;
	int i, j, p;
	bool have_parity_miss = false;

	BUG_ON(sh->batch_head);
	if (WARN_ON_ONCE(!ks))
		goto complete;
	b = ks->b; inv = ks->inv; row1 = ks->row1; dtbls1 = ks->dtbls1;
	srcsl = ks->srcsl; src = ks->src;

	/* slots to reconstruct (flagged by fetch_block) */
	for (i = 0; i < disks; i++)
		if (test_bit(R5_Wantcompute, &sh->dev[i].flags)) {
			if (nmiss < m)
				miss[nmiss] = i;
			nmiss++;
		}
	if (WARN_ON_ONCE(nmiss == 0 || nmiss > m ||
			 k > RAIDKM_MAX_STRIPE_DISKS))
		goto complete;

	/* k surviving uptodate slots to decode from.  fetch_block only
	 * requests this compute once at least k survivors are UPTODATE.
	 * Take them in generator-row order: the data slots, then the parity
	 * slots P, Q, ...  With one data block lost the set is then the other
	 * k - 1 data blocks plus P, whose decode row is all ones (a plain XOR,
	 * raidkm_decode_xor()); a set holding Q in place of P would need GF
	 * math.  Any k independent survivors decode correctly either way. */
	for (j = 0; j < k + m && nsrc < k; j++) {
		i = j < k ? raidkm_data_slot(sh, j) :
			    raidkm_parity_slot(sh, j - k);
		if (!test_bit(R5_Wantcompute, &sh->dev[i].flags) &&
		    test_bit(R5_UPTODATE, &sh->dev[i].flags))
			srcsl[nsrc++] = i;
	}
	if (nsrc < k) {
		/*
		 * A decode source vanished between fetch_block requesting this
		 * compute and it running here — typically a surviving disk
		 * failed mid-flight (the array gained a failure), so a slot that
		 * was an UPTODATE survivor is no longer usable.  This is an
		 * expected transient across a failure transition, not a bug.
		 * Abandon the compute WITHOUT marking the targets uptodate
		 * (claiming success on un-computed blocks would corrupt them),
		 * drop the compute request, and let the stripe be re-handled:
		 * md has already flagged the newly-failed member, so the next
		 * pass reconstructs from a valid survivor set.  The write path's
		 * schedule_reconstruction defer keeps the write held off until
		 * the failed data slots are genuinely reconstructed.
		 */
		for (i = 0; i < disks; i++)
			clear_bit(R5_Wantcompute, &sh->dev[i].flags);
		clear_bit(STRIPE_COMPUTE_RUN, &sh->state);
		/*
		 * Drop any write-path ops latched for this same raid_run_ops
		 * pass: without the decoded survivor they would prexor / drain /
		 * reconstruct parity from stale pages (silent corruption).  Reset
		 * the reconstruct state machine so the re-handle re-derives the
		 * compute + write from a valid survivor set.
		 */
		if (ops_request) {
			clear_bit(STRIPE_OP_RECONSTRUCT, ops_request);
			clear_bit(STRIPE_OP_PREXOR, ops_request);
			clear_bit(STRIPE_OP_BIODRAIN, ops_request);
			clear_bit(STRIPE_OP_PARTIAL_PARITY, ops_request);
		}
		/*
		 * Unwind the write-path latches too.  schedule_reconstruction
		 * (paired with this compute in the same handle pass) marked
		 * the draining data slots R5_LOCKED|R5_Wantdrain and the
		 * parity slots R5_LOCKED; their ops were just dropped above
		 * and no member I/O has been issued for them (writes only go
		 * out after ops_complete_reconstruct).  Left set, those
		 * R5_LOCKED bits make the stripe permanently unschedulable:
		 * need_this_block() skips locked slots and the dirtying path
		 * cannot relatch, so no re-derivation ever happens and the
		 * stripe spins on the handle list forever (observed as a
		 * degraded-write livelock in the el9 KASAN+lockdep gate:
		 * workers pinned in analyse_stripe, preread_active stuck,
		 * quiesce unkillable).
		 */
		if (sh->reconstruct_state == reconstruct_state_drain_run ||
		    sh->reconstruct_state == reconstruct_state_prexor_drain_run ||
		    sh->reconstruct_state == reconstruct_state_run) {
			for (i = 0; i < disks; i++) {
				struct r5dev *dev = &sh->dev[i];

				if (test_and_clear_bit(R5_Wantdrain, &dev->flags))
					clear_bit(R5_LOCKED, &dev->flags);
				else if (is_parity_disk(sh, i))
					clear_bit(R5_LOCKED, &dev->flags);
			}
		}
		sh->reconstruct_state = reconstruct_state_idle;
		set_bit(STRIPE_HANDLE, &sh->state);
		atomic_inc(&sh->count);
		raid5_release_stripe(sh);
		return NULL;
	}

	/* decode matrix = generator rows of the k survivors, then invert.
	 * The matrix is indexed by LOGICAL row (raidkm_matrix_row maps each
	 * physical survivor slot to its data/parity generator row), so the
	 * inverse recovers the k logical data values regardless of layout. */
	for (i = 0; i < k; i++) {
		int row = raidkm_matrix_row(sh, srcsl[i]);
		unsigned char *amat = raidkm_a_matrix(sh);
		for (j = 0; j < k; j++)
			b[i * k + j] = amat[row * k + j];
		src[i] = page_address(sh->dev[srcsl[i]].page) +
			 sh->dev[srcsl[i]].offset;
	}
	if (WARN_ON_ONCE(gf_invert_matrix(b, inv, k) < 0))
		goto complete;	/* singular: survivor set not independent */

	/* reconstruct each missing DATA slot one row at a time: the decode
	 * coefficients for logical data index d are inv[d].  One row per call
	 * keeps the table buffer a fixed k*32 bytes regardless of m. */
	for (p = 0; p < nmiss; p++) {
		int s = miss[p];
		int d;

		if (is_parity_disk(sh, s)) {
			have_parity_miss = true;
			continue;
		}
		d = raidkm_data_index(sh, s);
		for (j = 0; j < k; j++)
			row1[j] = inv[d * k + j];
		raidkm_ec_row(row1, k, src,
			      page_address(sh->dev[s].page) + sh->dev[s].offset,
			      bytes, NULL, NULL, dtbls1, false, NULL, 0, NULL);
	}

	/* missing PARITY slots: all data is present now, re-encode each */
	if (have_parity_miss) {
		unsigned char **data = src;	/* reuse the decode survivor buffer
						 * (the decode is finished here) */
		unsigned char *pdst = NULL, *qdst = NULL;

		for (i = 0; i < k; i++) {
			int slot = raidkm_data_slot(sh, i);
			data[i] = page_address(sh->dev[slot].page) +
				  sh->dev[slot].offset;
		}

		/* m == 2 with P and Q both lost: one gen_syndrome writes both */
		if (m == 2) {
			for (p = 0; p < nmiss; p++) {
				int s = miss[p];
				unsigned char *a = page_address(sh->dev[s].page) +
						   sh->dev[s].offset;

				if (s == raidkm_parity_slot(sh, 0))
					pdst = a;
				else if (s == raidkm_parity_slot(sh, 1))
					qdst = a;
			}
			if (!(pdst && qdst &&
			      raidkm_encode_pq2(k, data, pdst, qdst, bytes,
						ks->pw)))
				pdst = qdst = NULL;
		}
		for (p = 0; p < nmiss; p++) {
			int s = miss[p];
			int pj;			/* parity index of slot s */
			size_t toff;

			if (!is_parity_disk(sh, s) || pdst)
				continue;	/* data, or P+Q done above */
			pj = (s - sh->pd_idx + disks) % disks;
			toff = (size_t)pj * k * 32;
			/* the generator's own row for parity pj (P: all ones);
			 * Q at m == 2 may go to gen_syndrome, P into spare_page
			 * (no allocation here: this runs under the percpu lock) */
			raidkm_ec_row(raidkm_a_matrix(sh) + (size_t)(k + pj) * k,
				      k, data,
				      page_address(sh->dev[s].page) +
				      sh->dev[s].offset, bytes,
				      raidkm_g_gfni(sh) + toff,
				      raidkm_g_base(sh) + toff, NULL,
				      m == 2 && pj == 1 && percpu->spare_page,
				      percpu->spare_page ?
				      page_address(percpu->spare_page) : NULL,
				      PAGE_SIZE, ks->pw);
		}
	}

	/* Mark all reconstructed slots uptodate.  ops_complete_compute clears
	 * R5_Wantcompute on target/target2 (and BUG_ONs if it's already gone),
	 * so leave those two be and clear the flag on any extra slots here. */
	for (i = 0; i < disks; i++) {
		if (!test_bit(R5_Wantcompute, &sh->dev[i].flags))
			continue;
		set_bit(R5_UPTODATE, &sh->dev[i].flags);
		if (i != sh->ops.target && i != sh->ops.target2)
			clear_bit(R5_Wantcompute, &sh->dev[i].flags);
	}

complete:
	atomic_inc(&sh->count);
	ops_complete_compute(sh);
	return NULL;
}

static struct dma_async_tx_descriptor *
ops_run_compute6_1(struct stripe_head *sh, struct raid5_percpu *percpu)
{
	int disks = sh->disks;
	struct page **blocks = to_addr_page(percpu, 0);
	unsigned int *offs = to_addr_offs(sh, percpu);
	int target;
	int qd_idx = sh->qd_idx;
	struct dma_async_tx_descriptor *tx;
	struct async_submit_ctl submit;
	struct r5dev *tgt;
	struct page *dest;
	unsigned int dest_off;
	int i;
	int count;

	BUG_ON(sh->batch_head);
	if (sh->ops.target < 0)
		target = sh->ops.target2;
	else if (sh->ops.target2 < 0)
		target = sh->ops.target;
	else
		/* we should only have one valid target */
		BUG();
	BUG_ON(target < 0);
	pr_debug("%s: stripe %llu block: %d\n",
		__func__, (unsigned long long)sh->sector, target);

	tgt = &sh->dev[target];
	BUG_ON(!test_bit(R5_Wantcompute, &tgt->flags));
	dest = tgt->page;
	dest_off = tgt->offset;

	atomic_inc(&sh->count);

	if (target == qd_idx) {
		count = set_syndrome_sources(blocks, offs, sh, SYNDROME_SRC_ALL);
		blocks[count] = NULL; /* regenerating p is not necessary */
		BUG_ON(blocks[count+1] != dest); /* q should already be set */
		init_async_submit(&submit, ASYNC_TX_FENCE, NULL,
				  ops_complete_compute, sh,
				  to_addr_conv(sh, percpu, 0));
		tx = async_gen_syndrome(blocks, offs, count+2,
				RAID5_STRIPE_SIZE(sh->raid_conf), &submit);
	} else {
		/* Compute any data- or p-drive using XOR */
		count = 0;
		for (i = disks; i-- ; ) {
			if (i == target || i == qd_idx)
				continue;
			offs[count] = sh->dev[i].offset;
			blocks[count++] = sh->dev[i].page;
		}

		init_async_submit(&submit, ASYNC_TX_FENCE|ASYNC_TX_XOR_ZERO_DST,
				  NULL, ops_complete_compute, sh,
				  to_addr_conv(sh, percpu, 0));
		tx = async_xor_offs(dest, dest_off, blocks, offs, count,
				RAID5_STRIPE_SIZE(sh->raid_conf), &submit);
	}

	return tx;
}

static struct dma_async_tx_descriptor *
ops_run_compute6_2(struct stripe_head *sh, struct raid5_percpu *percpu)
{
	int i, count, disks = sh->disks;
	int syndrome_disks = sh->ddf_layout ? disks : disks-2;
	int d0_idx = raid6_d0(sh);
	int faila = -1, failb = -1;
	int target = sh->ops.target;
	int target2 = sh->ops.target2;
	struct r5dev *tgt = &sh->dev[target];
	struct r5dev *tgt2 = &sh->dev[target2];
	struct dma_async_tx_descriptor *tx;
	struct page **blocks = to_addr_page(percpu, 0);
	unsigned int *offs = to_addr_offs(sh, percpu);
	struct async_submit_ctl submit;

	BUG_ON(sh->batch_head);
	pr_debug("%s: stripe %llu block1: %d block2: %d\n",
		 __func__, (unsigned long long)sh->sector, target, target2);
	BUG_ON(target < 0 || target2 < 0);
	BUG_ON(!test_bit(R5_Wantcompute, &tgt->flags));
	BUG_ON(!test_bit(R5_Wantcompute, &tgt2->flags));

	/* we need to open-code set_syndrome_sources to handle the
	 * slot number conversion for 'faila' and 'failb'
	 */
	for (i = 0; i < disks ; i++) {
		offs[i] = 0;
		blocks[i] = NULL;
	}
	count = 0;
	i = d0_idx;
	do {
		int slot = raid6_idx_to_slot(i, sh, &count, syndrome_disks);

		offs[slot] = sh->dev[i].offset;
		blocks[slot] = sh->dev[i].page;

		if (i == target)
			faila = slot;
		if (i == target2)
			failb = slot;
		i = raid6_next_disk(i, disks);
	} while (i != d0_idx);

	BUG_ON(faila == failb);
	if (failb < faila)
		swap(faila, failb);
	pr_debug("%s: stripe: %llu faila: %d failb: %d\n",
		 __func__, (unsigned long long)sh->sector, faila, failb);

	atomic_inc(&sh->count);

	if (failb == syndrome_disks+1) {
		/* Q disk is one of the missing disks */
		if (faila == syndrome_disks) {
			/* Missing P+Q, just recompute */
			init_async_submit(&submit, ASYNC_TX_FENCE, NULL,
					  ops_complete_compute, sh,
					  to_addr_conv(sh, percpu, 0));
			return async_gen_syndrome(blocks, offs, syndrome_disks+2,
						  RAID5_STRIPE_SIZE(sh->raid_conf),
						  &submit);
		} else {
			struct page *dest;
			unsigned int dest_off;
			int data_target;
			int qd_idx = sh->qd_idx;

			/* Missing D+Q: recompute D from P, then recompute Q */
			if (target == qd_idx)
				data_target = target2;
			else
				data_target = target;

			count = 0;
			for (i = disks; i-- ; ) {
				if (i == data_target || i == qd_idx)
					continue;
				offs[count] = sh->dev[i].offset;
				blocks[count++] = sh->dev[i].page;
			}
			dest = sh->dev[data_target].page;
			dest_off = sh->dev[data_target].offset;
			init_async_submit(&submit,
					  ASYNC_TX_FENCE|ASYNC_TX_XOR_ZERO_DST,
					  NULL, NULL, NULL,
					  to_addr_conv(sh, percpu, 0));
			tx = async_xor_offs(dest, dest_off, blocks, offs, count,
				       RAID5_STRIPE_SIZE(sh->raid_conf),
				       &submit);

			count = set_syndrome_sources(blocks, offs, sh, SYNDROME_SRC_ALL);
			init_async_submit(&submit, ASYNC_TX_FENCE, tx,
					  ops_complete_compute, sh,
					  to_addr_conv(sh, percpu, 0));
			return async_gen_syndrome(blocks, offs, count+2,
						  RAID5_STRIPE_SIZE(sh->raid_conf),
						  &submit);
		}
	} else {
		init_async_submit(&submit, ASYNC_TX_FENCE, NULL,
				  ops_complete_compute, sh,
				  to_addr_conv(sh, percpu, 0));
		if (failb == syndrome_disks) {
			/* We're missing D+P. */
			return async_raid6_datap_recov(syndrome_disks+2,
						RAID5_STRIPE_SIZE(sh->raid_conf),
						faila,
						blocks, offs, &submit);
		} else {
			/* We're missing D+D. */
			return async_raid6_2data_recov(syndrome_disks+2,
						RAID5_STRIPE_SIZE(sh->raid_conf),
						faila, failb,
						blocks, offs, &submit);
		}
	}
}

static void ops_complete_prexor(void *stripe_head_ref)
{
	struct stripe_head *sh = stripe_head_ref;

	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	if (r5c_is_writeback(sh->raid_conf->log))
		/*
		 * raid5-cache write back uses orig_page during prexor.
		 * After prexor, it is time to free orig_page
		 */
		r5c_release_extra_page(sh);
}

static struct dma_async_tx_descriptor *
ops_run_prexor5(struct stripe_head *sh, struct raid5_percpu *percpu,
		struct dma_async_tx_descriptor *tx)
{
	int disks = sh->disks;
	struct page **xor_srcs = to_addr_page(percpu, 0);
	unsigned int *off_srcs = to_addr_offs(sh, percpu);
	int count = 0, pd_idx = sh->pd_idx, i;
	struct async_submit_ctl submit;

	/* existing parity data subtracted */
	unsigned int off_dest = off_srcs[count] = sh->dev[pd_idx].offset;
	struct page *xor_dest = xor_srcs[count++] = sh->dev[pd_idx].page;

	BUG_ON(sh->batch_head);
	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	for (i = disks; i--; ) {
		struct r5dev *dev = &sh->dev[i];
		/* Only process blocks that are known to be uptodate */
		if (test_bit(R5_InJournal, &dev->flags)) {
			/*
			 * For this case, PAGE_SIZE must be equal to 4KB and
			 * page offset is zero.
			 */
			off_srcs[count] = dev->offset;
			xor_srcs[count++] = dev->orig_page;
		} else if (test_bit(R5_Wantdrain, &dev->flags)) {
			off_srcs[count] = dev->offset;
			xor_srcs[count++] = dev->page;
		}
	}

	init_async_submit(&submit, ASYNC_TX_FENCE|ASYNC_TX_XOR_DROP_DST, tx,
			  ops_complete_prexor, sh, to_addr_conv(sh, percpu, 0));
	tx = async_xor_offs(xor_dest, off_dest, xor_srcs, off_srcs, count,
			RAID5_STRIPE_SIZE(sh->raid_conf), &submit);

	return tx;
}

/* Forward declarations: the ISA-L helpers live next to
 * ops_run_reconstruct6 (where they're primarily used) but
 * ops_run_prexor6 needs the update helper too. */
static void isal_update_syndrome_m(struct stripe_head *sh,
				   struct page **blocks, unsigned int *offs,
				   int k, size_t bytes);

static struct dma_async_tx_descriptor *
ops_run_prexor6(struct stripe_head *sh, struct raid5_percpu *percpu,
		struct dma_async_tx_descriptor *tx)
{
	struct r5conf *conf = sh->raid_conf;
	struct page **blocks = to_addr_page(percpu, 0);
	unsigned int *offs = to_addr_offs(sh, percpu);
	int count;
	struct async_submit_ctl submit;

	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	count = set_syndrome_sources(blocks, offs, sh, SYNDROME_SRC_WANT_DRAIN);

	if (is_raidkm(conf) && raidkm_sh_isal(conf, sh)) {
		/*
		 * raid_km redesign: m > 2 prexor uses ec_encode_data_update
		 * to fold the OLD data contribution out of parity in place.
		 * Synchronous — but if any predecessor tx (e.g. a compute
		 * op) is still in flight, the .page contents we read could
		 * be stale.  Quiesce first.  Returns NULL so the caller's
		 * biodrain doesn't try to chain off a stale tx.
		 */
		if (tx)
			async_tx_quiesce(&tx);
		isal_update_syndrome_m(sh, blocks, offs, count,
				       RAID5_STRIPE_SIZE(conf));
		ops_complete_prexor(sh);
		return NULL;
	}

	/*
	 * Stock raid6 P+Q path — also used by raidkm at m == 2.  raidkm's
	 * set_syndrome_sources lays data at blocks[i] (coeff 2^i) with P at
	 * blocks[k], Q at blocks[k+1] in PARITY_N order, which is byte-for-
	 * byte identical to ISA-L's m=2 encode (proven: same GF(2^8)/0x11d,
	 * gen=2, P=XOR, Q=Sum 2^i.D_i).  So the m=2 grow-to-m=3 prefix
	 * property is preserved even though the fast SIMD engine computes it.
	 */
	init_async_submit(&submit, ASYNC_TX_FENCE|ASYNC_TX_PQ_XOR_DST, tx,
			  ops_complete_prexor, sh, to_addr_conv(sh, percpu, 0));
	tx = async_gen_syndrome(blocks, offs, count+2,
			RAID5_STRIPE_SIZE(sh->raid_conf), &submit);

	return tx;
}

static struct dma_async_tx_descriptor *
ops_run_biodrain(struct stripe_head *sh, struct dma_async_tx_descriptor *tx)
{
	struct r5conf *conf = sh->raid_conf;
	int disks = sh->disks;
	int i;
	struct stripe_head *head_sh = sh;

	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	for (i = disks; i--; ) {
		struct r5dev *dev;
		struct bio *chosen;

		sh = head_sh;
		if (test_and_clear_bit(R5_Wantdrain, &head_sh->dev[i].flags)) {
			struct bio *wbi;

again:
			dev = &sh->dev[i];
			/*
			 * clear R5_InJournal, so when rewriting a page in
			 * journal, it is not skipped by r5l_log_stripe()
			 */
			clear_bit(R5_InJournal, &dev->flags);
			spin_lock_irq(&sh->stripe_lock);
			chosen = dev->towrite;
			dev->towrite = NULL;
			sh->overwrite_disks = 0;
			BUG_ON(dev->written);
			wbi = dev->written = chosen;
			spin_unlock_irq(&sh->stripe_lock);
			WARN_ON(dev->page != dev->orig_page);
			/* lost list: the bios going out now cover the block
			 * whole -- they, not ones queued later, take it off the
			 * list when they complete (handle_stripe_clean_event) */
			if (unlikely(conf->lost) && chosen &&
			    bio_op(chosen) != REQ_OP_DISCARD &&
			    atomic_long_read(&conf->lost->count)) {
				sector_t cov = dev->sector;
				struct bio *b;

				for (b = chosen; b && b->bi_iter.bi_sector <= cov &&
				     cov < dev->sector + RAID5_STRIPE_SECTORS(conf);
				     b = r5_next_bio(conf, b, dev->sector))
					if (bio_end_sector(b) > cov)
						cov = bio_end_sector(b);
				if (cov >= dev->sector + RAID5_STRIPE_SECTORS(conf))
					set_bit(R5_LostClear, &dev->flags);
			}

			while (wbi && wbi->bi_iter.bi_sector <
				dev->sector + RAID5_STRIPE_SECTORS(conf)) {
				if (wbi->bi_opf & REQ_FUA)
					set_bit(R5_WantFUA, &dev->flags);
				if (wbi->bi_opf & REQ_SYNC)
					set_bit(R5_SyncIO, &dev->flags);
				if (bio_op(wbi) == REQ_OP_DISCARD)
					set_bit(R5_Discard, &dev->flags);
				else {
					tx = async_copy_data(1, wbi, &dev->page,
							     dev->offset,
							     dev->sector, tx, sh,
							     r5c_is_writeback(conf->log));
					if (dev->page != dev->orig_page &&
					    !r5c_is_writeback(conf->log)) {
						set_bit(R5_SkipCopy, &dev->flags);
						clear_bit(R5_UPTODATE, &dev->flags);
						clear_bit(R5_OVERWRITE, &dev->flags);
					}
				}
				wbi = r5_next_bio(conf, wbi, dev->sector);
			}

			if (head_sh->batch_head) {
				sh = list_first_entry(&sh->batch_list,
						      struct stripe_head,
						      batch_list);
				if (sh == head_sh)
					continue;
				goto again;
			}
		}
	}

	return tx;
}

static void ops_complete_reconstruct(void *stripe_head_ref)
{
	struct stripe_head *sh = stripe_head_ref;
	int disks = sh->disks;
	int pd_idx = sh->pd_idx;
	int qd_idx = sh->qd_idx;
	int i;
	bool fua = false, sync = false, discard = false;

	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	for (i = disks; i--; ) {
		fua |= test_bit(R5_WantFUA, &sh->dev[i].flags);
		sync |= test_bit(R5_SyncIO, &sh->dev[i].flags);
		discard |= test_bit(R5_Discard, &sh->dev[i].flags);
	}

	for (i = disks; i--; ) {
		struct r5dev *dev = &sh->dev[i];

		if (dev->written || is_parity_disk(sh, i)) {
			if (!discard && !test_bit(R5_SkipCopy, &dev->flags)) {
				set_bit(R5_UPTODATE, &dev->flags);
				if (test_bit(STRIPE_EXPAND_READY, &sh->state))
					set_bit(R5_Expanded, &dev->flags);
			}
			if (fua)
				set_bit(R5_WantFUA, &dev->flags);
			if (sync)
				set_bit(R5_SyncIO, &dev->flags);
		}
	}

	if (sh->reconstruct_state == reconstruct_state_drain_run)
		sh->reconstruct_state = reconstruct_state_drain_result;
	else if (sh->reconstruct_state == reconstruct_state_prexor_drain_run)
		sh->reconstruct_state = reconstruct_state_prexor_drain_result;
	else {
		BUG_ON(sh->reconstruct_state != reconstruct_state_run);
		sh->reconstruct_state = reconstruct_state_result;
	}

	set_bit(STRIPE_HANDLE, &sh->state);
	raid5_release_stripe(sh);
}

static void
ops_run_reconstruct5(struct stripe_head *sh, struct raid5_percpu *percpu,
		     struct dma_async_tx_descriptor *tx)
{
	int disks = sh->disks;
	struct page **xor_srcs;
	unsigned int *off_srcs;
	struct async_submit_ctl submit;
	int count, pd_idx = sh->pd_idx, i;
	struct page *xor_dest;
	unsigned int off_dest;
	int prexor = 0;
	unsigned long flags;
	int j = 0;
	struct stripe_head *head_sh = sh;
	int last_stripe;

	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	for (i = 0; i < sh->disks; i++) {
		if (pd_idx == i)
			continue;
		if (!test_bit(R5_Discard, &sh->dev[i].flags))
			break;
	}
	if (i >= sh->disks) {
		atomic_inc(&sh->count);
		set_bit(R5_Discard, &sh->dev[pd_idx].flags);
		ops_complete_reconstruct(sh);
		return;
	}
again:
	count = 0;
	xor_srcs = to_addr_page(percpu, j);
	off_srcs = to_addr_offs(sh, percpu);
	/* check if prexor is active which means only process blocks
	 * that are part of a read-modify-write (written)
	 */
	if (head_sh->reconstruct_state == reconstruct_state_prexor_drain_run) {
		prexor = 1;
		off_dest = off_srcs[count] = sh->dev[pd_idx].offset;
		xor_dest = xor_srcs[count++] = sh->dev[pd_idx].page;
		for (i = disks; i--; ) {
			struct r5dev *dev = &sh->dev[i];
			if (head_sh->dev[i].written ||
			    test_bit(R5_InJournal, &head_sh->dev[i].flags)) {
				off_srcs[count] = dev->offset;
				xor_srcs[count++] = dev->page;
			}
		}
	} else {
		xor_dest = sh->dev[pd_idx].page;
		off_dest = sh->dev[pd_idx].offset;
		for (i = disks; i--; ) {
			struct r5dev *dev = &sh->dev[i];
			if (i != pd_idx) {
				off_srcs[count] = dev->offset;
				xor_srcs[count++] = dev->page;
			}
		}
	}

	/* 1/ if we prexor'd then the dest is reused as a source
	 * 2/ if we did not prexor then we are redoing the parity
	 * set ASYNC_TX_XOR_DROP_DST and ASYNC_TX_XOR_ZERO_DST
	 * for the synchronous xor case
	 */
	last_stripe = !head_sh->batch_head ||
		list_first_entry(&sh->batch_list,
				 struct stripe_head, batch_list) == head_sh;
	if (last_stripe) {
		flags = ASYNC_TX_ACK |
			(prexor ? ASYNC_TX_XOR_DROP_DST : ASYNC_TX_XOR_ZERO_DST);

		atomic_inc(&head_sh->count);
		init_async_submit(&submit, flags, tx, ops_complete_reconstruct, head_sh,
				  to_addr_conv(sh, percpu, j));
	} else {
		flags = prexor ? ASYNC_TX_XOR_DROP_DST : ASYNC_TX_XOR_ZERO_DST;
		init_async_submit(&submit, flags, tx, NULL, NULL,
				  to_addr_conv(sh, percpu, j));
	}

	if (unlikely(count == 1))
		tx = async_memcpy(xor_dest, xor_srcs[0], off_dest, off_srcs[0],
				RAID5_STRIPE_SIZE(sh->raid_conf), &submit);
	else
		tx = async_xor_offs(xor_dest, off_dest, xor_srcs, off_srcs, count,
				RAID5_STRIPE_SIZE(sh->raid_conf), &submit);
	if (!last_stripe) {
		j++;
		sh = list_first_entry(&sh->batch_list, struct stripe_head,
				      batch_list);
		goto again;
	}
}

/*
 * raid_km redesign: synchronous EC encode for m > 2.  Bypasses the
 * async_tx framework because raid6_call.gen_syndrome only knows P+Q
 * math; we go directly to ISA-L's ec_encode_data_*_gfni using the
 * conf->ec_g_tbls built at create-time.
 *
 * Layout contract from set_syndrome_sources (m > 2 path):
 *   blocks[0..k-1]   = data source pages
 *   blocks[k..k+m-1] = parity destination pages
 *
 * NULL entries in the data range stand in for the "empty zero page"
 * (matches what async_pq's do_sync_gen_syndrome does — see
 * lib/raid6/async_pq.c).  bytes is the per-disk transfer size,
 * always RAID5_STRIPE_SIZE.
 *
 * No async_tx descriptor is returned.  Caller is expected to invoke
 * ops_complete_reconstruct directly after this returns.
 */
static void isal_gen_syndrome_m(struct stripe_head *sh,
				struct raid5_percpu *percpu,
				struct page **blocks, unsigned int *offs,
				int k, size_t bytes)
{
	/* src reuses the per-cpu decode scratch (we run under conf->percpu->lock,
	 * sequentially with the other ops that use it). */
	unsigned char **src = ((struct raidkm_decode_scratch *)percpu->km_decode)->src;
	unsigned char *dst[RAIDKM_MAX_M];
	int m = raidkm_sh_m(sh);
	int i;

	if (WARN_ON_ONCE(k > RAIDKM_MAX_STRIPE_DISKS || m > RAIDKM_MAX_M))
		return;

	for (i = 0; i < k; i++)
		src[i] = blocks[i]
			? (unsigned char *)page_address(blocks[i]) + offs[i]
			: (unsigned char *)raid6_get_zero_page(); /* RHEL 10.2 port fix #2 */
	for (i = 0; i < m; i++)
		dst[i] = (unsigned char *)page_address(blocks[k + i]) + offs[k + i];

	/* ec_encode_data_avx{2,512}_gfni self-wrap kernel_fpu_begin/end
	 * (see isa-l/gfni_glue.c).  ec_encode_data_base is plain C.  Do
	 * NOT wrap again here — nested kernel_fpu_begin corrupts the
	 * preempt count and panics on the first encode. */
	if (isal_have_avx512_gfni())
		ec_encode_data_avx512_gfni(bytes, k, m, raidkm_g_gfni(sh),
					   src, dst);
	else if (isal_have_gfni())
		ec_encode_data_avx2_gfni(bytes, k, m, raidkm_g_gfni(sh),
					 src, dst);
	else
		ec_encode_data_base(bytes, k, m, raidkm_g_base(sh),
				    src, dst);
}

/*
 * raid_km redesign: incremental parity update for m > 2 RMW.
 *
 * Used twice in the RMW dance:
 *   - Prexor pass (srctype = SYNDROME_SRC_WANT_DRAIN): the data slots
 *     about to be overwritten still hold the OLD payload on-disk and
 *     in sh->dev[i].page.  Folding that contribution into the existing
 *     parity buffers XOR-cancels it (in GF(2), add == sub).
 *   - Post-biodrain reconstruct pass (srctype = SYNDROME_SRC_WRITTEN):
 *     the same slots now hold the NEW payload (biodrain copied bio
 *     data into .page).  Folding that contribution in re-adds it.
 *   The net effect across both passes is exactly the parity delta —
 *   parity_after = parity_before XOR g[r][i] * (new XOR old).
 *
 * Layout contract (same as isal_gen_syndrome_m): set_syndrome_sources
 * for m > 2 puts data sources at blocks[0..k-1] (NULL for inactive
 * slots) and parity destinations at blocks[k..k+m-1].
 *
 * ec_encode_data_update_*_gfni self-wrap kernel_fpu — do NOT wrap.
 */
static void isal_update_syndrome_m(struct stripe_head *sh,
				   struct page **blocks, unsigned int *offs,
				   int k, size_t bytes)
{
	unsigned char *coding[RAIDKM_MAX_M];
	int m = raidkm_sh_m(sh);
	int i;

	if (WARN_ON_ONCE(m > RAIDKM_MAX_M))
		return;

	for (i = 0; i < m; i++)
		coding[i] = (unsigned char *)page_address(blocks[k + i]) +
			    offs[k + i];

	for (i = 0; i < k; i++) {
		unsigned char *src;

		if (!blocks[i])
			continue;
		src = (unsigned char *)page_address(blocks[i]) + offs[i];

		if (isal_have_avx512_gfni())
			ec_encode_data_update_avx512_gfni(bytes, k, m, i,
							  raidkm_g_gfni(sh),
							  src, coding);
		else if (isal_have_gfni())
			ec_encode_data_update_avx2_gfni(bytes, k, m, i,
							raidkm_g_gfni(sh),
							src, coding);
		else
			ec_encode_data_update_base(bytes, k, m, i,
						   raidkm_g_base(sh),
						   src, coding);
	}
}

/*
 * raid_km redesign: compute all m partial parities for a PPL-logged
 * partial-stripe write into sh->ppl_pages[0..m-1].  Synchronous (called
 * from ops_run_partial_parity after the caller has quiesced any tx).
 *
 * Closing the write hole for arbitrary m means logging ALL m partial
 * parities, not just the single XOR parity raid5 PPL logs.
 *
 * RMW (reconstruct_state_prexor_drain_run): ops_run_prexor6 has already
 *   folded the OLD data being overwritten out of the parity dev pages, so
 *   each parity page already holds parity-over-unmodified-data == the
 *   partial parity.  Just copy them (m==2 P+Q via async_gen_syndrome's
 *   PQ_XOR_DST, m>2 via isal_update_syndrome_m — both leave PP in place).
 * RCW (reconstruct_state_drain_run): the not-overwritten data slots were
 *   read and are R5_UPTODATE; the slots being written are not UPTODATE yet
 *   (biodrain runs after this op).  Encode the UPTODATE data slots, in
 *   their natural disk positions so the GF coefficients match, into the m
 *   PP pages.
 *
 * PPL requires PAGE_SIZE == 4096 == DEFAULT_STRIPE_SIZE, so dev/ppl pages
 * are full pages at offset 0 and RAID5_STRIPE_SIZE == PAGE_SIZE.
 */
void raidkm_compute_partial_parity(struct stripe_head *sh)
{
	struct r5conf *conf = sh->raid_conf;
	int m = raidkm_sh_m(sh);
	int k = sh->disks - m;
	size_t bytes = RAID5_STRIPE_SIZE(conf);
	int i, j;

	if (sh->reconstruct_state == reconstruct_state_prexor_drain_run) {
		/* parity index j lives at physical slot raidkm_parity_slot() */
		for (j = 0; j < m; j++)
			memcpy(page_address(sh->ppl_pages[j]),
			       page_address(sh->dev[raidkm_parity_slot(sh, j)].page),
			       bytes);
		return;
	}

	if (sh->reconstruct_state != reconstruct_state_drain_run)
		return;

	if (m == 2 && k >= 2) {	/* raid6 wants at least 4 disks */
		/*
		 * P+Q over the UPTODATE (not-overwritten) data via raid6_call;
		 * zero-page fill for non-contributing slots preserves the 2^i
		 * coefficient by logical position.  gen_syndrome overwrites the
		 * dst.  Feed data in LOGICAL order (index i), reading each from
		 * its physical slot, so the positional coefficient is correct
		 * under either layout.
		 */
		void *ptrs[RAIDKM_MAX_STRIPE_DISKS];

		for (i = 0; i < k; i++) {
			int slot = raidkm_data_slot(sh, i);
			ptrs[i] = test_bit(R5_UPTODATE, &sh->dev[slot].flags)
				? page_address(sh->dev[slot].page)
				: (void *)raid6_get_zero_page(); /* RHEL 10.2 port fix #2 */
		}
		ptrs[k]     = page_address(sh->ppl_pages[0]);
		ptrs[k + 1] = page_address(sh->ppl_pages[1]);
		raid6_call.gen_syndrome(k + 2, bytes, ptrs);
		return;
	}

	/*
	 * m > 2: accumulate each UPTODATE data slot into the zeroed PP pages
	 * with ISA-L ec_encode_data_update (applies the per-column coeff).
	 * The column index is the LOGICAL data index i; read the page from
	 * its physical slot.
	 */
	{
		unsigned char *cod[RAIDKM_MAX_M];

		for (j = 0; j < m; j++) {
			cod[j] = page_address(sh->ppl_pages[j]);
			memset(cod[j], 0, bytes);
		}
		for (i = 0; i < k; i++) {
			int slot = raidkm_data_slot(sh, i);
			unsigned char *src;

			if (!test_bit(R5_UPTODATE, &sh->dev[slot].flags))
				continue;
			src = page_address(sh->dev[slot].page);
			if (isal_have_avx512_gfni())
				ec_encode_data_update_avx512_gfni(bytes, k, m, i,
						raidkm_g_gfni(sh), src, cod);
			else if (isal_have_gfni())
				ec_encode_data_update_avx2_gfni(bytes, k, m, i,
						raidkm_g_gfni(sh), src, cod);
			else
				ec_encode_data_update_base(bytes, k, m, i,
						raidkm_g_base(sh), src, cod);
		}
	}
}

/*
 * raid_km redesign: PPL recovery encode.  src[0..k-1] point to the modified
 * data read back from disk (the raid6_empty_zero_page address for positions
 * not modified by the logged write); cod[0..m-1] receive encode_j(modified
 * data).  The caller XORs in the stored partial parities afterwards
 * (P_j = PP_j ^ encode_j(modified) — GF add is XOR for every parity).
 *
 * Runs once during assembly, so the plain-C base path is fine (no GFNI).
 * Unreachable since 2026-11-16: ppl_init_log refuses PPL on level 71
 * (failed power-cut testing).  Kept for a future fix; k here is the
 * pool's data width, which would also be wrong on a declustered pool.
 */
void raidkm_ppl_encode_modified(struct r5conf *conf, void **src,
				void **cod, size_t bytes)
{
	int m = conf->m;
	int k = conf->raid_disks - conf->max_degraded;

	WARN_ON_ONCE(conf->dcl);

	/* raid6 wants at least 4 disks: k == 1 takes ISA-L, as
	 * raidkm_compute_partial_parity() does, so both sides agree */
	if (m == 2 && k >= 2) {
		void *ptrs[RAIDKM_MAX_STRIPE_DISKS];
		int c;

		for (c = 0; c < k; c++)
			ptrs[c] = src[c];
		ptrs[k]     = cod[0];
		ptrs[k + 1] = cod[1];
		raid6_call.gen_syndrome(k + 2, bytes, ptrs);
	} else {
		/*
		 * PPL recovery runs at assembly against the current geometry
		 * (no reshape region distinction here), so use the current
		 * base tables directly.
		 */
		ec_encode_data_base(bytes, k, m, conf->ec_g_tbls_base,
				    (unsigned char **)src, (unsigned char **)cod);
	}
}

static void
ops_run_reconstruct6(struct stripe_head *sh, struct raid5_percpu *percpu,
		     struct dma_async_tx_descriptor *tx)
{
	struct async_submit_ctl submit;
	struct page **blocks;
	unsigned int *offs;
	int count, i, j = 0;
	struct stripe_head *head_sh = sh;
	int last_stripe;
	int synflags;
	unsigned long txflags;

	pr_debug("%s: stripe %llu\n", __func__, (unsigned long long)sh->sector);

	for (i = 0; i < sh->disks; i++) {
		if (is_parity_disk(sh, i))
			continue;
		if (!test_bit(R5_Discard, &sh->dev[i].flags))
			break;
	}
	if (i >= sh->disks) {
		int p, j;
		atomic_inc(&sh->count);
		set_bit(R5_Discard, &sh->dev[sh->pd_idx].flags);
		for_each_intermediate_parity(sh, p, j)
			set_bit(R5_Discard, &sh->dev[p].flags);
		set_bit(R5_Discard, &sh->dev[sh->qd_idx].flags);
		ops_complete_reconstruct(sh);
		return;
	}

again:
	blocks = to_addr_page(percpu, j);
	offs = to_addr_offs(sh, percpu);

	if (sh->reconstruct_state == reconstruct_state_prexor_drain_run) {
		synflags = SYNDROME_SRC_WRITTEN;
		txflags = ASYNC_TX_ACK | ASYNC_TX_PQ_XOR_DST;
	} else {
		synflags = SYNDROME_SRC_ALL;
		txflags = ASYNC_TX_ACK;
	}

	count = set_syndrome_sources(blocks, offs, sh, synflags);
	last_stripe = !head_sh->batch_head ||
		list_first_entry(&sh->batch_list,
				 struct stripe_head, batch_list) == head_sh;

	if (is_raidkm(sh->raid_conf) && raidkm_sh_isal(sh->raid_conf, sh)) {
		/*
		 * raid_km redesign: bypass async_gen_syndrome (raid6_call
		 * P+Q only) for m > 2.  Two dispatch shapes:
		 *   SYNDROME_SRC_ALL    : full-stripe write / RCW — encode
		 *                         all parity from scratch.
		 *   SYNDROME_SRC_WRITTEN: post-biodrain RMW pass — fold the
		 *                         NEW data contribution into the
		 *                         parity that ops_run_prexor6
		 *                         already had the OLD contribution
		 *                         folded out of.
		 *
		 * tx may carry an in-flight biodrain (async_copy_data) that
		 * hasn't finished writing the NEW data into .page yet.
		 * Quiesce before reading, otherwise we'd encode stale bytes
		 * and the parity would not match a fresh full-stripe encode.
		 */
		if (tx)
			async_tx_quiesce(&tx);
		if (synflags == SYNDROME_SRC_WRITTEN)
			isal_update_syndrome_m(sh, blocks, offs,
					       count,
					       RAID5_STRIPE_SIZE(sh->raid_conf));
		else
			isal_gen_syndrome_m(sh, percpu, blocks, offs,
					    count,
					    RAID5_STRIPE_SIZE(sh->raid_conf));
		if (last_stripe) {
			atomic_inc(&head_sh->count);
			ops_complete_reconstruct(head_sh);
		}
	} else {
		if (last_stripe) {
			atomic_inc(&head_sh->count);
			init_async_submit(&submit, txflags, tx,
					  ops_complete_reconstruct,
					  head_sh, to_addr_conv(sh, percpu, j));
		} else
			init_async_submit(&submit, 0, tx, NULL, NULL,
					  to_addr_conv(sh, percpu, j));
		tx = async_gen_syndrome(blocks, offs, count+2,
				RAID5_STRIPE_SIZE(sh->raid_conf),  &submit);
	}
	if (!last_stripe) {
		j++;
		sh = list_first_entry(&sh->batch_list, struct stripe_head,
				      batch_list);
		goto again;
	}
}

static void ops_complete_check(void *stripe_head_ref)
{
	struct stripe_head *sh = stripe_head_ref;

	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	sh->check_state = check_state_check_result;
	set_bit(STRIPE_HANDLE, &sh->state);
	raid5_release_stripe(sh);
}

static void ops_run_check_p(struct stripe_head *sh, struct raid5_percpu *percpu)
{
	int disks = sh->disks;
	int pd_idx = sh->pd_idx;
	int qd_idx = sh->qd_idx;
	struct page *xor_dest;
	unsigned int off_dest;
	struct page **xor_srcs = to_addr_page(percpu, 0);
	unsigned int *off_srcs = to_addr_offs(sh, percpu);
	struct dma_async_tx_descriptor *tx;
	struct async_submit_ctl submit;
	int count;
	int i;

	pr_debug("%s: stripe %llu\n", __func__,
		(unsigned long long)sh->sector);

	BUG_ON(sh->batch_head);
	count = 0;
	xor_dest = sh->dev[pd_idx].page;
	off_dest = sh->dev[pd_idx].offset;
	off_srcs[count] = off_dest;
	xor_srcs[count++] = xor_dest;
	for (i = disks; i--; ) {
		if (is_parity_disk(sh, i))
			continue;
		off_srcs[count] = sh->dev[i].offset;
		xor_srcs[count++] = sh->dev[i].page;
	}

	init_async_submit(&submit, 0, NULL, NULL, NULL,
			  to_addr_conv(sh, percpu, 0));
	tx = async_xor_val_offs(xor_dest, off_dest, xor_srcs, off_srcs, count,
			   RAID5_STRIPE_SIZE(sh->raid_conf),
			   &sh->ops.zero_sum_result, &submit);

	atomic_inc(&sh->count);
	init_async_submit(&submit, ASYNC_TX_ACK, tx, ops_complete_check, sh, NULL);
	tx = async_trigger_callback(&submit);
}

static void ops_run_check_pq(struct stripe_head *sh, struct raid5_percpu *percpu, int checkp)
{
	struct r5conf *conf = sh->raid_conf;
	struct page **srcs = to_addr_page(percpu, 0);
	unsigned int *offs = to_addr_offs(sh, percpu);
	struct async_submit_ctl submit;
	int count;

	pr_debug("%s: stripe %llu checkp: %d\n", __func__,
		(unsigned long long)sh->sector, checkp);

	BUG_ON(sh->batch_head);
	count = set_syndrome_sources(srcs, offs, sh, SYNDROME_SRC_ALL);

	if (is_raidkm(conf) && raidkm_sh_isal(conf, sh)) {
		/*
		 * raid_km redesign: m > 2 scrub.  set_syndrome_sources put the
		 * data pages at srcs[0..k-1] and the on-disk parity at
		 * srcs[k..k+m-1].  Re-encode each parity row from the data into
		 * percpu->spare_page (one row at a time — the per-row table is
		 * already at conf->ec_g_tbls[p*k*32]) and compare to what's on
		 * disk.  In repair mode (not MD_RECOVERY_CHECK) fix any mismatch
		 * in place; handle_parity_checks6 then marks the corrected slots
		 * R5_Wantwrite.  zero_sum_result carries a per-parity mismatch
		 * bitmask (bit p == parity slot k+p).
		 *
		 * Synchronous, like ops_run_reconstruct6's m > 2 path.
		 * ec_encode_data_*_gfni self-wrap kernel_fpu — do NOT wrap.
		 */
		int k = count, m = raidkm_sh_m(sh), i, p, result = 0;
		size_t bytes = RAID5_STRIPE_SIZE(conf);
		bool repair = !test_bit(MD_RECOVERY_CHECK, &conf->mddev->recovery);
		unsigned char **data = ((struct raidkm_decode_scratch *)percpu->km_decode)->src;
		unsigned char *spare = page_address(percpu->spare_page);

		if (!WARN_ON_ONCE(k > RAIDKM_MAX_STRIPE_DISKS || m > RAIDKM_MAX_M)) {
			for (i = 0; i < k; i++)
				data[i] = page_address(srcs[i]) + offs[i];
			for (p = 0; p < m; p++) {
				int pslot = raidkm_parity_slot(sh, p);
				unsigned char *pq = page_address(srcs[k + p]) + offs[k + p];
				unsigned char *dst[1] = { spare };
				size_t toff = (size_t)p * k * 32;
				bool uptodate = test_bit(R5_UPTODATE, &sh->dev[pslot].flags);

				/*
				 * Parity page not read?  Two very different cases:
				 *  - genuinely failed/absent disk: nothing to compare
				 *    and no way to write a repair back -> skip (a
				 *    degraded scrub still verifies surviving parity).
				 *  - recoverable READ ERROR on an ONLINE disk, i.e. an
				 *    integrity layer (dm-integrity / T10-PI) flagged a
				 *    silently-corrupt parity block as EIO: it IS a
				 *    detected mismatch — count it, and in repair mode
				 *    re-encode the correct parity and force a rewrite so
				 *    it self-heals.  Without this a corrupt parity block
				 *    at m>2 is never repaired (m==2 heals via the stock
				 *    path), silently leaving the array under-protected.
				 */
				if (!uptodate) {
					struct md_rdev *prdev = conf->disks[
						raidkm_sh_pdisk(conf, sh, pslot)].rdev;

					if (!test_bit(R5_ReadError, &sh->dev[pslot].flags) ||
					    !prdev || test_bit(Faulty, &prdev->flags))
						continue;	/* can't heal a dead disk */
					result |= 1 << p;
					if (!repair)
						continue;	/* check-only: count, don't repair */
				}

				/* rows of 0/1 (P, and Q at k == 1) take plain XOR */
				raidkm_ec_row(raidkm_a_matrix(sh) + (size_t)(k + p) * k,
					      k, data, dst[0], bytes,
					      raidkm_g_gfni(sh) + toff,
					      raidkm_g_base(sh) + toff, NULL,
					      false, NULL, 0, NULL);

				if (!uptodate) {
					/* healing a corrupt/unreadable parity on a live
					 * disk: overwrite with the reconstructed parity
					 * (result bit already set above). */
					memcpy(pq, spare, bytes);
				} else if (memcmp(spare, pq, bytes)) {
					result |= 1 << p;
					if (repair)
						memcpy(pq, spare, bytes);
				}
			}
		}
		sh->ops.zero_sum_result = result;
		atomic_inc(&sh->count);
		ops_complete_check(sh);
		return;
	}

	if (!checkp)
		srcs[count] = NULL;

	atomic_inc(&sh->count);
	init_async_submit(&submit, ASYNC_TX_ACK, NULL, ops_complete_check,
			  sh, to_addr_conv(sh, percpu, 0));
	async_syndrome_val(srcs, offs, count+2,
			   RAID5_STRIPE_SIZE(sh->raid_conf),
			   &sh->ops.zero_sum_result, percpu->spare_page, 0, &submit);
}

static void raid_run_ops(struct stripe_head *sh, unsigned long ops_request)
{
	int overlap_clear = 0, i, disks = sh->disks;
	struct dma_async_tx_descriptor *tx = NULL;
	struct r5conf *conf = sh->raid_conf;
	int level = conf->effective_level;
	struct raid5_percpu *percpu;

	local_lock(&conf->percpu->lock);
	percpu = this_cpu_ptr(conf->percpu);
	if (test_bit(STRIPE_OP_BIOFILL, &ops_request)) {
		ops_run_biofill(sh);
		overlap_clear++;
	}

	if (test_bit(STRIPE_OP_COMPUTE_BLK, &ops_request)) {
		if (is_raidkm(conf))
			/* generic RS decode (PARITY_N, any m) — replaces the
			 * raid6 P+Q compute for raidkm at every m */
			tx = ops_run_compute_km(sh, percpu, &ops_request);
		else if (level < 6)
			tx = ops_run_compute5(sh, percpu);
		else {
			if (sh->ops.target2 < 0 || sh->ops.target < 0)
				tx = ops_run_compute6_1(sh, percpu);
			else
				tx = ops_run_compute6_2(sh, percpu);
		}
		/* terminate the chain if reconstruct is not set to be run */
		if (tx && !test_bit(STRIPE_OP_RECONSTRUCT, &ops_request))
			async_tx_ack(tx);
	}

	if (test_bit(STRIPE_OP_PREXOR, &ops_request)) {
		if (level < 6)
			tx = ops_run_prexor5(sh, percpu, tx);
		else
			tx = ops_run_prexor6(sh, percpu, tx);
	}

	if (test_bit(STRIPE_OP_PARTIAL_PARITY, &ops_request))
		tx = ops_run_partial_parity(sh, percpu, tx);

	if (test_bit(STRIPE_OP_BIODRAIN, &ops_request)) {
		tx = ops_run_biodrain(sh, tx);
		overlap_clear++;
	}

	if (test_bit(STRIPE_OP_RECONSTRUCT, &ops_request)) {
		if (level < 6)
			ops_run_reconstruct5(sh, percpu, tx);
		else
			ops_run_reconstruct6(sh, percpu, tx);
	}

	if (test_bit(STRIPE_OP_CHECK, &ops_request)) {
		if (sh->check_state == check_state_run)
			ops_run_check_p(sh, percpu);
		else if (sh->check_state == check_state_run_q)
			ops_run_check_pq(sh, percpu, 0);
		else if (sh->check_state == check_state_run_pq)
			ops_run_check_pq(sh, percpu, 1);
		else
			BUG();
	}

	if (overlap_clear && !sh->batch_head) {
		for (i = disks; i--; ) {
			struct r5dev *dev = &sh->dev[i];
			if (test_and_clear_bit(R5_Overlap, &dev->flags))
				wake_up_bit(&dev->flags, R5_Overlap);
		}
	}
	local_unlock(&conf->percpu->lock);
}

static void free_stripe(struct kmem_cache *sc, struct stripe_head *sh)
{
#if PAGE_SIZE != DEFAULT_STRIPE_SIZE
	kfree(sh->pages);
#endif
	{
		int _j;
		for (_j = 0; _j < RAIDKM_MAX_M; _j++)
			if (sh->ppl_pages[_j])
				__free_page(sh->ppl_pages[_j]);
	}
	kmem_cache_free(sc, sh);
}

static struct stripe_head *alloc_stripe(struct kmem_cache *sc, gfp_t gfp,
	int disks, struct r5conf *conf)
{
	struct stripe_head *sh;

	sh = kmem_cache_zalloc(sc, gfp);
	if (sh) {
		spin_lock_init(&sh->stripe_lock);
		spin_lock_init(&sh->batch_lock);
		INIT_LIST_HEAD(&sh->batch_list);
		INIT_LIST_HEAD(&sh->csum_list);
		INIT_LIST_HEAD(&sh->lru);
		INIT_LIST_HEAD(&sh->r5c);
		INIT_LIST_HEAD(&sh->log_list);
		atomic_set(&sh->count, 1);
		sh->raid_conf = conf;
		sh->log_start = MaxSector;

		if (raid5_has_ppl(conf)) {
			/* one partial-parity page per parity (m); raid5 has m==1 */
			int np = conf->m > 0 ? conf->m : 1;
			int j;
			for (j = 0; j < np; j++) {
				sh->ppl_pages[j] = alloc_page(gfp);
				if (!sh->ppl_pages[j]) {
					free_stripe(sc, sh);
					return NULL;
				}
			}
		}
#if PAGE_SIZE != DEFAULT_STRIPE_SIZE
		if (init_stripe_shared_pages(sh, conf, disks)) {
			free_stripe(sc, sh);
			return NULL;
		}
#endif
	}
	return sh;
}
static int grow_one_stripe(struct r5conf *conf, gfp_t gfp)
{
	struct stripe_head *sh;

	sh = alloc_stripe(conf->slab_cache, gfp, conf->pool_size, conf);
	if (!sh)
		return 0;

	if (grow_buffers(sh, gfp)) {
		shrink_buffers(sh);
		free_stripe(conf->slab_cache, sh);
		return 0;
	}
	sh->hash_lock_index =
		conf->max_nr_stripes % NR_STRIPE_HASH_LOCKS;
	/* we just created an active stripe so... */
	atomic_inc(&conf->active_stripes);

	raid5_release_stripe(sh);
	WRITE_ONCE(conf->max_nr_stripes, conf->max_nr_stripes + 1);
	return 1;
}

static int grow_stripes(struct r5conf *conf, int num)
{
	struct kmem_cache *sc;
	size_t namelen = sizeof(conf->cache_name[0]);
	int devs = max(conf->raid_disks, conf->previous_raid_disks);

	if (mddev_is_dm(conf->mddev))
		snprintf(conf->cache_name[0], namelen,
			"raid%d-%p", conf->level, conf->mddev);
	else
		snprintf(conf->cache_name[0], namelen,
			"raid%d-%s", conf->level, mdname(conf->mddev));
	snprintf(conf->cache_name[1], namelen, "%.27s-alt", conf->cache_name[0]);

	conf->active_name = 0;
	sc = kmem_cache_create(conf->cache_name[conf->active_name],
			       struct_size_t(struct stripe_head, dev, devs),
			       0, SLAB_HWCACHE_ALIGN, NULL);
	if (!sc)
		return 1;
	conf->slab_cache = sc;
	conf->pool_size = devs;
	while (num--)
		if (!grow_one_stripe(conf, GFP_KERNEL))
			return 1;

	return 0;
}

/**
 * scribble_alloc - allocate percpu scribble buffer for required size
 *		    of the scribble region
 * @percpu: from for_each_present_cpu() of the caller
 * @num: total number of disks in the array
 * @cnt: scribble objs count for required size of the scribble region
 *
 * The scribble buffer size must be enough to contain:
 * 1/ a struct page pointer for each device in the array +2
 * 2/ room to convert each entry in (1) to its corresponding dma
 *    (dma_map_page()) or page (page_address()) address.
 *
 * Note: the +2 is for the destination buffers of the ddf/raid6 case where we
 * calculate over all devices (not just the data blocks), using zeros in place
 * of the P and Q blocks.
 */
static int scribble_alloc(struct raid5_percpu *percpu,
			  int num, int cnt)
{
	size_t obj_size =
		sizeof(struct page *) * (num + 2) +
		sizeof(addr_conv_t) * (num + 2) +
		sizeof(unsigned int) * (num + 2);
	void *scribble;

	/*
	 * If here is in raid array suspend context, it is in memalloc noio
	 * context as well, there is no potential recursive memory reclaim
	 * I/Os with the GFP_KERNEL flag.
	 */
	scribble = kvmalloc_array(cnt, obj_size, GFP_KERNEL);
	if (!scribble)
		return -ENOMEM;

	kvfree(percpu->scribble);

	percpu->scribble = scribble;
	percpu->scribble_obj_size = obj_size;
	return 0;
}

static int resize_chunks(struct r5conf *conf, int new_disks, int new_sectors)
{
	unsigned long cpu;
	int err = 0;

	/* Never shrink. */
	if (conf->scribble_disks >= new_disks &&
	    conf->scribble_sectors >= new_sectors)
		return 0;

	raid5_quiesce(conf->mddev, true);
	cpus_read_lock();

	for_each_present_cpu(cpu) {
		struct raid5_percpu *percpu;

		percpu = per_cpu_ptr(conf->percpu, cpu);
		err = scribble_alloc(percpu, new_disks,
				     new_sectors / RAID5_STRIPE_SECTORS(conf));
		if (err)
			break;
	}

	cpus_read_unlock();
	raid5_quiesce(conf->mddev, false);

	if (!err) {
		conf->scribble_disks = new_disks;
		conf->scribble_sectors = new_sectors;
	}
	return err;
}

static int resize_stripes(struct r5conf *conf, int newsize)
{
	/* Make all the stripes able to hold 'newsize' devices.
	 * New slots in each stripe get 'page' set to a new page.
	 *
	 * This happens in stages:
	 * 1/ create a new kmem_cache and allocate the required number of
	 *    stripe_heads.
	 * 2/ gather all the old stripe_heads and transfer the pages across
	 *    to the new stripe_heads.  This will have the side effect of
	 *    freezing the array as once all stripe_heads have been collected,
	 *    no IO will be possible.  Old stripe heads are freed once their
	 *    pages have been transferred over, and the old kmem_cache is
	 *    freed when all stripes are done.
	 * 3/ reallocate conf->disks to be suitable bigger.  If this fails,
	 *    we simple return a failure status - no need to clean anything up.
	 * 4/ allocate new pages for the new slots in the new stripe_heads.
	 *    If this fails, we don't bother trying the shrink the
	 *    stripe_heads down again, we just leave them as they are.
	 *    As each stripe_head is processed the new one is released into
	 *    active service.
	 *
	 * Once step2 is started, we cannot afford to wait for a write,
	 * so we use GFP_NOIO allocations.
	 */
	struct stripe_head *osh, *nsh;
	LIST_HEAD(newstripes);
	struct disk_info *ndisks;
	int err = 0;
	struct kmem_cache *sc;
	int i;
	int hash, cnt;

	md_allow_write(conf->mddev);

	/* Step 1 */
	sc = kmem_cache_create(conf->cache_name[1-conf->active_name],
			       struct_size_t(struct stripe_head, dev, newsize),
			       0, SLAB_HWCACHE_ALIGN, NULL);
	if (!sc)
		return -ENOMEM;

	/* Need to ensure auto-resizing doesn't interfere */
	mutex_lock(&conf->cache_size_mutex);

	for (i = conf->max_nr_stripes; i; i--) {
		nsh = alloc_stripe(sc, GFP_KERNEL, newsize, conf);
		if (!nsh)
			break;

		list_add(&nsh->lru, &newstripes);
	}
	if (i) {
		/* didn't get enough, give up */
		while (!list_empty(&newstripes)) {
			nsh = list_entry(newstripes.next, struct stripe_head, lru);
			list_del(&nsh->lru);
			free_stripe(sc, nsh);
		}
		kmem_cache_destroy(sc);
		mutex_unlock(&conf->cache_size_mutex);
		return -ENOMEM;
	}
	/* Step 2 - Must use GFP_NOIO now.
	 * OK, we have enough stripes, start collecting inactive
	 * stripes and copying them over
	 */
	hash = 0;
	cnt = 0;
	list_for_each_entry(nsh, &newstripes, lru) {
		lock_device_hash_lock(conf, hash);
		wait_event_cmd(conf->wait_for_stripe,
				    !list_empty(conf->inactive_list + hash),
				    unlock_device_hash_lock(conf, hash),
				    lock_device_hash_lock(conf, hash));
		osh = get_free_stripe(conf, hash);
		unlock_device_hash_lock(conf, hash);

#if PAGE_SIZE != DEFAULT_STRIPE_SIZE
	for (i = 0; i < osh->nr_pages; i++) {
		nsh->pages[i] = osh->pages[i];
		osh->pages[i] = NULL;
	}
#endif
		for(i=0; i<conf->pool_size; i++) {
			nsh->dev[i].page = osh->dev[i].page;
			nsh->dev[i].orig_page = osh->dev[i].page;
			nsh->dev[i].offset = osh->dev[i].offset;
		}
		nsh->hash_lock_index = hash;
		free_stripe(conf->slab_cache, osh);
		cnt++;
		if (cnt >= conf->max_nr_stripes / NR_STRIPE_HASH_LOCKS +
		    !!((conf->max_nr_stripes % NR_STRIPE_HASH_LOCKS) > hash)) {
			hash++;
			cnt = 0;
		}
	}
	kmem_cache_destroy(conf->slab_cache);

	/* Step 3.
	 * At this point, we are holding all the stripes so the array
	 * is completely stalled, so now is a good time to resize
	 * conf->disks and the scribble region
	 */
	ndisks = kcalloc(newsize, sizeof(struct disk_info), GFP_NOIO);
	if (ndisks) {
		for (i = 0; i < conf->pool_size; i++)
			ndisks[i] = conf->disks[i];

		for (i = conf->pool_size; i < newsize; i++) {
			ndisks[i].extra_page = alloc_page(GFP_NOIO);
			if (!ndisks[i].extra_page)
				err = -ENOMEM;
		}

		if (err) {
			for (i = conf->pool_size; i < newsize; i++)
				if (ndisks[i].extra_page)
					put_page(ndisks[i].extra_page);
			kfree(ndisks);
		} else {
			kfree(conf->disks);
			conf->disks = ndisks;
		}
	} else
		err = -ENOMEM;

	conf->slab_cache = sc;
	conf->active_name = 1-conf->active_name;

	/* Step 4, return new stripes to service */
	while(!list_empty(&newstripes)) {
		nsh = list_entry(newstripes.next, struct stripe_head, lru);
		list_del_init(&nsh->lru);

#if PAGE_SIZE != DEFAULT_STRIPE_SIZE
		for (i = 0; i < nsh->nr_pages; i++) {
			if (nsh->pages[i])
				continue;
			nsh->pages[i] = alloc_page(GFP_NOIO);
			if (!nsh->pages[i])
				err = -ENOMEM;
		}

		for (i = conf->raid_disks; i < newsize; i++) {
			if (nsh->dev[i].page)
				continue;
			nsh->dev[i].page = raid5_get_dev_page(nsh, i);
			nsh->dev[i].orig_page = nsh->dev[i].page;
			nsh->dev[i].offset = raid5_get_page_offset(nsh, i);
		}
#else
		for (i=conf->raid_disks; i < newsize; i++)
			if (nsh->dev[i].page == NULL) {
				struct page *p = alloc_page(GFP_NOIO);
				nsh->dev[i].page = p;
				nsh->dev[i].orig_page = p;
				nsh->dev[i].offset = 0;
				if (!p)
					err = -ENOMEM;
			}
#endif
		raid5_release_stripe(nsh);
	}
	/* critical section pass, GFP_NOIO no longer needed */

	if (!err)
		conf->pool_size = newsize;
	mutex_unlock(&conf->cache_size_mutex);

	return err;
}

static int drop_one_stripe(struct r5conf *conf)
{
	struct stripe_head *sh;
	int hash = (conf->max_nr_stripes - 1) & STRIPE_HASH_LOCKS_MASK;

	spin_lock_irq(conf->hash_locks + hash);
	sh = get_free_stripe(conf, hash);
	spin_unlock_irq(conf->hash_locks + hash);
	if (!sh)
		return 0;
	BUG_ON(atomic_read(&sh->count));
	shrink_buffers(sh);
	free_stripe(conf->slab_cache, sh);
	atomic_dec(&conf->active_stripes);
	WRITE_ONCE(conf->max_nr_stripes, conf->max_nr_stripes - 1);
	return 1;
}

static void shrink_stripes(struct r5conf *conf)
{
	while (conf->max_nr_stripes &&
	       drop_one_stripe(conf))
		;

	kmem_cache_destroy(conf->slab_cache);
	conf->slab_cache = NULL;
}

static void raid5_end_read_request(struct bio * bi)
{
	struct stripe_head *sh = bi->bi_private;
	struct r5conf *conf = sh->raid_conf;
	int disks = sh->disks, i, pd;
	struct md_rdev *rdev = NULL;
	sector_t s;

	for (i=0 ; i<disks; i++)
		if (bi == &sh->dev[i].req)
			break;

	pr_debug("end_read_request %llu/%d, count: %d, error %d.\n",
		(unsigned long long)sh->sector, i, atomic_read(&sh->count),
		bi->bi_status);
	if (i == disks) {
		BUG();
		return;
	}
	/* declustered: the physical disk this read was issued to (read map;
	 * stable for an issued read -- marks only advance, and mapping
	 * retreats happen under a full quiesce with no stripes in flight).
	 * Keys the rdev lookup AND the csum verify below. */
	pd = raidkm_sh_pdisk(conf, sh, i);
	if (test_bit(R5_ReadRepl, &sh->dev[i].flags))
		/* If replacement finished while this request was outstanding,
		 * 'replacement' might be NULL already.
		 * In that case it moved down to 'rdev'.
		 * rdev is not removed until all requests are finished.
		 */
		rdev = conf->disks[pd].replacement;
	if (!rdev)
		rdev = conf->disks[pd].rdev;

	if (use_new_offset(conf, sh))
		s = sh->sector + rdev->new_data_offset;
	else
		s = sh->sector + rdev->data_offset;
	if (!bi->bi_status) {
		/*
		 * Native checksum: decide the verify BEFORE R5_UPTODATE becomes
		 * visible.  analyse_stripe gates R5_Wantfill on !R5_CsumPending,
		 * so if an unverified block were published UPTODATE first, a
		 * concurrently running handle_stripe (raid5_sync_request and
		 * retry_aligned_read call it directly) could hand the bytes to
		 * the reader -- or feed them to a reconstruction -- in the
		 * window before the gate went up.  Raising the gate first
		 * closes that: both bits live in dev->flags, so same-word
		 * coherence orders the two set_bit()s for every observer.
		 *
		 * The verify itself: lock-free expected-CRC lookup
		 * (raidkm_csum_peek: pending xarray, then RCU page-slot read) +
		 * crc32c in place -- nothing sleeps, legal in completion
		 * context (dm-integrity 'I' mode verifies in end_io the same
		 * way).  A resident tag that matches needs NO gate and no
		 * hops: the hot path.  Only a non-resident page (the fetch
		 * could block) or an inline mismatch defers to the shard
		 * worker, which re-checks under the shard lock (a fast-path
		 * mismatch may be a benign race) before a confirmed mismatch
		 * feeds the R5_ReadError/R5_IntegrityHeal heal.  Data AND
		 * parity are covered; a SYNCING stripe always defers (the
		 * worker owns the rederive-on-resync refresh).  R5_InJournal
		 * prexor reads land in orig_page, not dev->page, so they are
		 * excluded rather than verified against the wrong buffer.
		 * The worker is queued AFTER R5_UPTODATE below.
		 */
		if (conf->csum &&
		    !test_bit(R5_ReadRepl, &sh->dev[i].flags) &&
		    !test_bit(R5_InJournal, &sh->dev[i].flags) &&
		    test_bit(In_sync, &rdev->flags)) {
			bool defer;

			if (raidkm_csum_rederive(conf)) {
				/* resync window: stored CRCs are stale; only a
				 * SYNCING stripe has (refresh) work to do */
				defer = test_bit(STRIPE_SYNCING, &sh->state);
			} else {
				unsigned long blk =
					raidkm_csum_blkidx(conf, sh->sector);
				u32 want;
				int hit = raidkm_csum_peek(conf, pd, blk, &want);

				if (hit == 0)
					defer = false;	/* no stored CRC */
				else
					defer = hit < 0 ||
						raidkm_block_crc(conf,
							sh->dev[i].page,
							sh->dev[i].offset) != want;
			}
			if (defer)
				set_bit(R5_CsumPending, &sh->dev[i].flags);
		}
		set_bit(R5_UPTODATE, &sh->dev[i].flags);
		if (test_bit(R5_ReadError, &sh->dev[i].flags)) {
			/* Note that this cannot happen on a
			 * replacement device.  We just fail those on
			 * any error
			 */
			pr_info_ratelimited(
				"md/raid:%s: read error corrected (%lu sectors at %llu on %pg)\n",
				mdname(conf->mddev), RAID5_STRIPE_SECTORS(conf),
				(unsigned long long)s,
				rdev->bdev);
			atomic_add(RAID5_STRIPE_SECTORS(conf), &rdev->corrected_errors);
			clear_bit(R5_ReadError, &sh->dev[i].flags);
			clear_bit(R5_ReWrite, &sh->dev[i].flags);
		} else if (test_bit(R5_ReadNoMerge, &sh->dev[i].flags))
			clear_bit(R5_ReadNoMerge, &sh->dev[i].flags);

		if (test_bit(R5_InJournal, &sh->dev[i].flags))
			/*
			 * end read for a page in journal, this
			 * must be preparing for prexor in rmw
			 */
			set_bit(R5_OrigPageUPTDODATE, &sh->dev[i].flags);

		if (atomic_read(&rdev->read_errors))
			atomic_set(&rdev->read_errors, 0);

		/*
		 * Native checksum: the read succeeded at the block layer;
		 * verify the bytes against our stored CRC.  On mismatch, inject
		 * a logical read failure from this (success) branch -- both
		 * branches share the STRIPE_HANDLE tail below, and R5_ReadError
		 * makes analyse_stripe treat the slot as failed -> reconstruct
		 * from the surviving blocks (which now EXCLUDE this corrupt one).
		 * Go straight to R5_ReadError (a CRC mismatch is deterministic,
		 * so the error-branch reread is pointless) and stay out of the
		 * error branch's disk-fail accounting.  W3 in the plan doc.
		 *
		 * P2: verify PARITY slots too, not just data.  A per-block CRC
		 * LOCATES a corrupt parity block, so a mixed data+parity scrub
		 * excludes the corrupt parity as a decode source instead of
		 * consuming it (closing the "trust-data flaw"), and
		 * handle_parity_checks6 / ops_run_check_pq heal + count it via
		 * the same R5_ReadError branch a dm-integrity EIO drives.
		 * R5_IntegrityHeal stays DATA-only: it is the durable marker for
		 * a data block whose R5_ReadError is cleared mid multi-pass
		 * parity repair; parity heals via the check path, so setting the
		 * marker there is unnecessary and this matches the dm-integrity
		 * corrupt-parity signal (which is also data-only, :3835) exactly.
		 */
		/*
		 * Native checksum: the gate was raised before R5_UPTODATE
		 * above; queue the deferred verify only now, AFTER R5_UPTODATE
		 * is visible -- the worker skips (without lowering the gate) a
		 * gated dev that is not yet UPTODATE, relying on this queue to
		 * re-run it.
		 */
		if (conf->csum &&
		    test_bit(R5_CsumPending, &sh->dev[i].flags))
			raidkm_csum_queue_verify(conf, sh);
	} else {
		int retry = 0;
		int set_bad = 0;

		clear_bit(R5_UPTODATE, &sh->dev[i].flags);
		if (bi->bi_status == BLK_STS_PROTECTION &&
		    !is_parity_disk(sh, i) &&
		    !test_bit(R5_ReadRepl, &sh->dev[i].flags) &&
		    test_bit(In_sync, &rdev->flags))
			/* Integrity layer flagged silent corruption on a live
			 * DATA disk.  Mark a durable heal so the reconstructed
			 * block is rewritten even if an m>2 parity repair holds
			 * the stripe long enough for the read-error lifecycle to
			 * clear R5_ReadError first (mixed data+parity one-pass
			 * heal — see the R5_IntegrityHeal loop in handle_stripe). */
			set_bit(R5_IntegrityHeal, &sh->dev[i].flags);
		if (!(bi->bi_status == BLK_STS_PROTECTION))
			atomic_inc(&rdev->read_errors);
		if (test_bit(R5_ReadRepl, &sh->dev[i].flags))
			pr_warn_ratelimited(
				"md/raid:%s: read error on replacement device (sector %llu on %pg).\n",
				mdname(conf->mddev),
				(unsigned long long)s,
				rdev->bdev);
		else if (conf->mddev->degraded >= conf->max_degraded) {
			set_bad = 1;
			pr_warn_ratelimited(
				"md/raid:%s: read error not correctable (sector %llu on %pg).\n",
				mdname(conf->mddev),
				(unsigned long long)s,
				rdev->bdev);
		} else if (test_bit(R5_ReWrite, &sh->dev[i].flags)) {
			/* Oh, no!!! */
			set_bad = 1;
			pr_warn_ratelimited(
				"md/raid:%s: read error NOT corrected!! (sector %llu on %pg).\n",
				mdname(conf->mddev),
				(unsigned long long)s,
				rdev->bdev);
		} else if (atomic_read(&rdev->read_errors)
			 > conf->max_nr_stripes) {
			if (!test_bit(Faulty, &rdev->flags)) {
				pr_warn("md/raid:%s: %d read_errors > %d stripes\n",
				    mdname(conf->mddev),
				    atomic_read(&rdev->read_errors),
				    conf->max_nr_stripes);
				pr_warn("md/raid:%s: Too many read errors, failing device %pg.\n",
				    mdname(conf->mddev), rdev->bdev);
			}
		} else
			retry = 1;
		if (set_bad && test_bit(In_sync, &rdev->flags)
		    && !test_bit(R5_ReadNoMerge, &sh->dev[i].flags))
			retry = 1;
		if (retry)
			if (sh->qd_idx >= 0 && sh->pd_idx == i)
				set_bit(R5_ReadError, &sh->dev[i].flags);
			else if (test_bit(R5_ReadNoMerge, &sh->dev[i].flags)) {
				set_bit(R5_ReadError, &sh->dev[i].flags);
				clear_bit(R5_ReadNoMerge, &sh->dev[i].flags);
			} else
				set_bit(R5_ReadNoMerge, &sh->dev[i].flags);
		else {
			clear_bit(R5_ReadError, &sh->dev[i].flags);
			clear_bit(R5_ReWrite, &sh->dev[i].flags);
			if (!(set_bad
			      && test_bit(In_sync, &rdev->flags)
			      && rk_set_badblocks(
				      rdev, sh->sector, RAID5_STRIPE_SECTORS(conf), 0)))
				md_error(conf->mddev, rdev);
		}
	}
	rdev_dec_pending(rdev, conf->mddev);
	bio_uninit(bi);
	clear_bit(R5_LOCKED, &sh->dev[i].flags);
	set_bit(STRIPE_HANDLE, &sh->state);
	raid5_release_stripe(sh);
}

static void raid5_end_write_request(struct bio *bi)
{
	struct stripe_head *sh = bi->bi_private;
	struct r5conf *conf = sh->raid_conf;
	int disks = sh->disks, i;
	struct md_rdev *rdev;
	int replacement = 0;

	for (i = 0 ; i < disks; i++) {
		/* WRITE-side map: must match the ops_run_io issue lookup
		 * (the Phase-3 write redirect only ever switches a fixed
		 * missing disk for a fixed healthy spare between issue and
		 * completion — never mid-flight for a given row) */
		int pd = raidkm_sh_pdisk_w(conf, sh, i);

		if (bi == &sh->dev[i].req) {
			rdev = conf->disks[pd].rdev;
			break;
		}
		if (bi == &sh->dev[i].rreq) {
			rdev = conf->disks[pd].replacement;
			if (rdev)
				replacement = 1;
			else
				/* rdev was removed and 'replacement'
				 * replaced it.  rdev is not removed
				 * until all requests are finished.
				 */
				rdev = conf->disks[pd].rdev;
			break;
		}
	}
	pr_debug("end_write_request %llu/%d, count %d, error: %d.\n",
		(unsigned long long)sh->sector, i, atomic_read(&sh->count),
		bi->bi_status);
	if (i == disks) {
		BUG();
		return;
	}
	if (replacement) {
		if (bi->bi_status)
			md_error(conf->mddev, rdev);
		else if (rk_has_badblock(rdev, sh->sector,
					 RAID5_STRIPE_SECTORS(conf)))
			set_bit(R5_MadeGoodRepl, &sh->dev[i].flags);
	} else {
		if (bi->bi_status) {
			set_bit(STRIPE_DEGRADED, &sh->state);
			set_bit(WriteErrorSeen, &rdev->flags);
			set_bit(R5_WriteError, &sh->dev[i].flags);
			if (!test_and_set_bit(WantReplacement, &rdev->flags))
				set_bit(MD_RECOVERY_NEEDED,
					&rdev->mddev->recovery);
		} else if (rk_has_badblock(rdev, sh->sector,
					   RAID5_STRIPE_SECTORS(conf))) {
			set_bit(R5_MadeGood, &sh->dev[i].flags);
			if (test_bit(R5_ReadError, &sh->dev[i].flags))
				/* That was a successful write so make
				 * sure it looks like we already did
				 * a re-write.
				 */
				set_bit(R5_ReWrite, &sh->dev[i].flags);
		}
	}
	/* A successful write to a data slot restores correct on-disk contents,
	 * satisfying any pending integrity-heal (the block was flagged silently
	 * corrupt on read).  Drop the marker so the handle_stripe R5_IntegrityHeal
	 * loop does not redundantly rewrite the block or over-count healed_blocks
	 * after a user write races ahead of the heal. */
	if (!replacement && !bi->bi_status)
		clear_bit(R5_IntegrityHeal, &sh->dev[i].flags);
	rdev_dec_pending(rdev, conf->mddev);

	if (sh->batch_head && bi->bi_status && !replacement)
		set_bit(STRIPE_BATCH_ERR, &sh->batch_head->state);

	bio_uninit(bi);
	if (!test_and_clear_bit(R5_DOUBLE_LOCKED, &sh->dev[i].flags)) {
		/* stash mode: one of the record's blocks is written -- the
		 * last of its writes, the replacement's copy too */
		if (unlikely(conf->stash) &&
		    test_and_clear_bit(R5_StashRec, &sh->dev[i].flags) &&
		    sh->stash_st)
			atomic_dec(&sh->stash_st->wpending);
		clear_bit(R5_LOCKED, &sh->dev[i].flags);
	}
	set_bit(STRIPE_HANDLE, &sh->state);
	raidkm_row_wput(conf, sh);

	if (sh->batch_head && sh != sh->batch_head)
		raid5_release_stripe(sh->batch_head);
	raid5_release_stripe(sh);
}

static void raid5_error(struct mddev *mddev, struct md_rdev *rdev)
{
	struct r5conf *conf = mddev->private;
	unsigned long flags;
	pr_debug("raid456: error called\n");

	pr_crit("md/raid:%s: Disk failure on %pg, disabling device.\n",
		mdname(mddev), rdev->bdev);

	spin_lock_irqsave(&conf->device_lock, flags);
	set_bit(Faulty, &rdev->flags);
	clear_bit(In_sync, &rdev->flags);
	mddev->degraded = raid5_calc_degraded(conf);

	if (has_failed(conf)) {
		set_bit(MD_BROKEN, &conf->mddev->flags);
		raidkm_recovery_disabled_snapshot(conf, mddev);

		pr_crit("md/raid:%s: Cannot continue operation (%d/%d failed).\n",
			mdname(mddev), mddev->degraded, conf->raid_disks);
	} else {
		pr_crit("md/raid:%s: Operation continuing on %d devices.\n",
			mdname(mddev), conf->raid_disks - mddev->degraded);
	}

	/* Declustered auto-arm: this context cannot journal the spare
	 * assignment, so only park the failed slot; raid5d arms it via
	 * raidkm_dcl_arm() (which re-validates — a replacement-device
	 * failure with the primary alive is dropped there).  3b: park
	 * whenever the assignment table has room; arming waits for any
	 * running population (-EBUSY, retried every raid5d pass) so
	 * sequential failures populate one after the other. */
	if (conf->dcl && conf->dcl_auto &&
	    !test_bit(MD_BROKEN, &conf->mddev->flags) &&
	    conf->nreb < (int)conf->dcl->s && conf->reb_want < 0 &&
	    rdev->raid_disk >= 0)
		conf->reb_want = rdev->raid_disk;

	spin_unlock_irqrestore(&conf->device_lock, flags);
	set_bit(MD_RECOVERY_INTR, &mddev->recovery);

	set_bit(Blocked, &rdev->flags);
	set_mask_bits(&mddev->sb_flags, 0,
		      BIT(MD_SB_CHANGE_DEVS) | BIT(MD_SB_CHANGE_PENDING));
	r5c_update_on_rdev_error(mddev, rdev);
}

/*
 * Input: a 'big' sector number,
 * Output: index of the data and parity disk, and the sector # in them.
 */
sector_t raid5_compute_sector(struct r5conf *conf, sector_t r_sector,
			      int previous, int *dd_idx,
			      struct stripe_head *sh)
{
	sector_t stripe, stripe2;
	sector_t chunk_number;
	unsigned int chunk_offset;
	int pd_idx, qd_idx;
	int ddf_layout = 0;
	sector_t new_sector;
	int algorithm = previous ? conf->prev_algo
				 : conf->algorithm;
	unsigned int sectors_per_chunk = previous ? conf->prev_chunk_sectors
					 : conf->chunk_sectors;
	int raid_disks = previous ? conf->previous_raid_disks
				  : conf->raid_disks;
	/*
	 * data_disks is this geometry's parity count subtracted from its disk
	 * count.  An add-parity reshape changes the parity count, so the
	 * previous geometry uses prev_m (== m for grow-data and every non-raidkm
	 * level, where max_degraded == m too).
	 */
	int data_disks = raid_disks - (previous ? conf->prev_m : conf->m);

	/* First compute the information on this sector */

	/*
	 * Compute the chunk number and the sector offset inside the chunk
	 */
	chunk_offset = sector_div(r_sector, sectors_per_chunk);
	chunk_number = r_sector;

	/*
	 * Compute the stripe number
	 */
	stripe = chunk_number;
	*dd_idx = sector_div(stripe, data_disks);
	stripe2 = stripe;
	/*
	 * Select the parity disk based on the user selected algorithm.
	 * Switch on effective_level so raid_km (level 71) takes the
	 * level-6 path without needing a separate case.
	 *
	 * raid_km redesign: for m > 2 we use a fixed ALGORITHM_PARITY_N
	 * style layout — data at disk indices [0, raid_disks - m),
	 * parity at [raid_disks - m, raid_disks).  pd_idx and qd_idx
	 * encode the first and last parity disks respectively;
	 * intermediate parity indices are pd_idx+1 .. qd_idx-1.  This
	 * dodges all the rotating-layout complexity in raid5/raid6.
	 */
	pd_idx = qd_idx = -1;
	if (is_raidkm(conf)) {
		int m = raid_disks - data_disks;	/* parity count */

		if (conf->dcl) {
			/* Declustered (1c): logical chunk -> (row, group,
			 * slot) through the permutation map; parity sits at
			 * the group tail (PARITY_N within the g-wide group),
			 * so pd/qd are constant.  The caller derives the
			 * stripe-identity group via raidkm_dcl_group_of().
			 * chunk_number is the LOGICAL chunk; the generic
			 * data_disks-based dd_idx/stripe computed above are
			 * simply overwritten here. */
			struct dcl_addr a;
			/* During a reshape the OLD (prev_dcl) map serves
			 * chunks above the frontier and the NEW (dcl) map
			 * those below.  The stripe path passes `previous`
			 * explicitly (from get_reshape_loc): honoring it here
			 * makes the geometry choice race-free against frontier
			 * movement AND correct for a g-changing reshape, where
			 * old and new packings genuinely differ.  previous==0
			 * callers (steady state, behind-region I/O, straggler
			 * aligned-read retries submitted before the reshape
			 * armed) stay frontier-keyed via geom_for_chunk, which
			 * resolves the same geometry deterministically (the
			 * frontier only advances, and behind chunks stay
			 * behind).  Identity == conf->dcl with no reshape. */
			struct dcl_geom *ge = previous ?
				READ_ONCE(conf->prev_dcl) : NULL;

			if (!ge)
				ge = raidkm_dcl_geom_for_chunk(conf,
							       chunk_number);
			dcl_forward(ge, chunk_number, &a);
			*dd_idx = a.slot;
			pd_idx = ge->k;
			qd_idx = ge->g - 1;
			stripe = a.row;
			goto out_pq;
		}

		/*
		 * The m parity slots are pd_idx .. pd_idx+m-1 (mod N); data
		 * index d lands at slot (pd_idx + m + d) mod N.
		 *
		 *   PARITY_N : pd_idx == data_disks (fixed) -> parity at the
		 *              tail [k, N), data slot == data index.
		 *   rotating : pd_idx rotates one disk leftward per stripe
		 *              (generalized left-symmetric), spreading parity
		 *              and reads across all members.
		 *
		 * The qd_idx / dd_idx formulas below are identical for both;
		 * only the pd_idx choice differs, so the rest of the personality
		 * is layout-agnostic via raidkm_data_slot()/raidkm_parity_slot().
		 */
		if (conf->rotating)
			pd_idx = raid_disks - 1 - sector_div(stripe2, raid_disks);
		else
			pd_idx = data_disks;
		qd_idx = (pd_idx + m - 1) % raid_disks;
		*dd_idx = (pd_idx + m + *dd_idx) % raid_disks;
		goto out_pq;
	}
	switch(conf->effective_level) {
	case 4:
		pd_idx = data_disks;
		break;
	case 5:
		switch (algorithm) {
		case ALGORITHM_LEFT_ASYMMETRIC:
			pd_idx = data_disks - sector_div(stripe2, raid_disks);
			if (*dd_idx >= pd_idx)
				(*dd_idx)++;
			break;
		case ALGORITHM_RIGHT_ASYMMETRIC:
			pd_idx = sector_div(stripe2, raid_disks);
			if (*dd_idx >= pd_idx)
				(*dd_idx)++;
			break;
		case ALGORITHM_LEFT_SYMMETRIC:
			pd_idx = data_disks - sector_div(stripe2, raid_disks);
			*dd_idx = (pd_idx + 1 + *dd_idx) % raid_disks;
			break;
		case ALGORITHM_RIGHT_SYMMETRIC:
			pd_idx = sector_div(stripe2, raid_disks);
			*dd_idx = (pd_idx + 1 + *dd_idx) % raid_disks;
			break;
		case ALGORITHM_PARITY_0:
			pd_idx = 0;
			(*dd_idx)++;
			break;
		case ALGORITHM_PARITY_N:
			pd_idx = data_disks;
			break;
		default:
			BUG();
		}
		break;
	case 6:

		switch (algorithm) {
		case ALGORITHM_LEFT_ASYMMETRIC:
			pd_idx = raid_disks - 1 - sector_div(stripe2, raid_disks);
			qd_idx = pd_idx + 1;
			if (pd_idx == raid_disks-1) {
				(*dd_idx)++;	/* Q D D D P */
				qd_idx = 0;
			} else if (*dd_idx >= pd_idx)
				(*dd_idx) += 2; /* D D P Q D */
			break;
		case ALGORITHM_RIGHT_ASYMMETRIC:
			pd_idx = sector_div(stripe2, raid_disks);
			qd_idx = pd_idx + 1;
			if (pd_idx == raid_disks-1) {
				(*dd_idx)++;	/* Q D D D P */
				qd_idx = 0;
			} else if (*dd_idx >= pd_idx)
				(*dd_idx) += 2; /* D D P Q D */
			break;
		case ALGORITHM_LEFT_SYMMETRIC:
			pd_idx = raid_disks - 1 - sector_div(stripe2, raid_disks);
			qd_idx = (pd_idx + 1) % raid_disks;
			*dd_idx = (pd_idx + 2 + *dd_idx) % raid_disks;
			break;
		case ALGORITHM_RIGHT_SYMMETRIC:
			pd_idx = sector_div(stripe2, raid_disks);
			qd_idx = (pd_idx + 1) % raid_disks;
			*dd_idx = (pd_idx + 2 + *dd_idx) % raid_disks;
			break;

		case ALGORITHM_PARITY_0:
			pd_idx = 0;
			qd_idx = 1;
			(*dd_idx) += 2;
			break;
		case ALGORITHM_PARITY_N:
			pd_idx = data_disks;
			qd_idx = data_disks + 1;
			break;

		case ALGORITHM_ROTATING_ZERO_RESTART:
			/* Exactly the same as RIGHT_ASYMMETRIC, but or
			 * of blocks for computing Q is different.
			 */
			pd_idx = sector_div(stripe2, raid_disks);
			qd_idx = pd_idx + 1;
			if (pd_idx == raid_disks-1) {
				(*dd_idx)++;	/* Q D D D P */
				qd_idx = 0;
			} else if (*dd_idx >= pd_idx)
				(*dd_idx) += 2; /* D D P Q D */
			ddf_layout = 1;
			break;

		case ALGORITHM_ROTATING_N_RESTART:
			/* Same a left_asymmetric, by first stripe is
			 * D D D P Q  rather than
			 * Q D D D P
			 */
			stripe2 += 1;
			pd_idx = raid_disks - 1 - sector_div(stripe2, raid_disks);
			qd_idx = pd_idx + 1;
			if (pd_idx == raid_disks-1) {
				(*dd_idx)++;	/* Q D D D P */
				qd_idx = 0;
			} else if (*dd_idx >= pd_idx)
				(*dd_idx) += 2; /* D D P Q D */
			ddf_layout = 1;
			break;

		case ALGORITHM_ROTATING_N_CONTINUE:
			/* Same as left_symmetric but Q is before P */
			pd_idx = raid_disks - 1 - sector_div(stripe2, raid_disks);
			qd_idx = (pd_idx + raid_disks - 1) % raid_disks;
			*dd_idx = (pd_idx + 1 + *dd_idx) % raid_disks;
			ddf_layout = 1;
			break;

		case ALGORITHM_LEFT_ASYMMETRIC_6:
			/* RAID5 left_asymmetric, with Q on last device */
			pd_idx = data_disks - sector_div(stripe2, raid_disks-1);
			if (*dd_idx >= pd_idx)
				(*dd_idx)++;
			qd_idx = raid_disks - 1;
			break;

		case ALGORITHM_RIGHT_ASYMMETRIC_6:
			pd_idx = sector_div(stripe2, raid_disks-1);
			if (*dd_idx >= pd_idx)
				(*dd_idx)++;
			qd_idx = raid_disks - 1;
			break;

		case ALGORITHM_LEFT_SYMMETRIC_6:
			pd_idx = data_disks - sector_div(stripe2, raid_disks-1);
			*dd_idx = (pd_idx + 1 + *dd_idx) % (raid_disks-1);
			qd_idx = raid_disks - 1;
			break;

		case ALGORITHM_RIGHT_SYMMETRIC_6:
			pd_idx = sector_div(stripe2, raid_disks-1);
			*dd_idx = (pd_idx + 1 + *dd_idx) % (raid_disks-1);
			qd_idx = raid_disks - 1;
			break;

		case ALGORITHM_PARITY_0_6:
			pd_idx = 0;
			(*dd_idx)++;
			qd_idx = raid_disks - 1;
			break;

		default:
			BUG();
		}
		break;
	}

out_pq:
	if (sh) {
		sh->pd_idx = pd_idx;
		sh->qd_idx = qd_idx;
		sh->ddf_layout = ddf_layout;
	}
	/*
	 * Finally, compute the new sector number
	 */
	new_sector = (sector_t)stripe * sectors_per_chunk + chunk_offset;
	return new_sector;
}

sector_t raid5_compute_blocknr(struct stripe_head *sh, int i, int previous)
{
	struct r5conf *conf = sh->raid_conf;
	int raid_disks = sh->disks;
	/* previous geometry uses prev_m (see raid5_compute_sector); the inverse
	 * map must agree with the forward map's data-disk count. */
	int data_disks = raid_disks - (previous ? conf->prev_m : conf->m);
	sector_t new_sector = sh->sector, check;
	unsigned int sectors_per_chunk = previous ? conf->prev_chunk_sectors
					 : conf->chunk_sectors;
	int algorithm = previous ? conf->prev_algo
				 : conf->algorithm;
	sector_t stripe;
	int chunk_offset;
	sector_t chunk_number;
	int dummy1, dd_idx = i;
	sector_t r_sector;
	struct stripe_head sh2;

	chunk_offset = sector_div(new_sector, sectors_per_chunk);
	stripe = new_sector;

	if (i == sh->pd_idx)
		return 0;
	/*
	 * raid_km redesign: invert the slot mapping.  rel is the slot's
	 * position relative to pd_idx (mod N): the first m positions are
	 * parity (return 0), the rest are data carrying logical index
	 * rel - m.  This single modular form covers PARITY_N (pd_idx == k,
	 * no wrap) and rotating (pd_idx varies, parity block may wrap).
	 */
	if (is_raidkm(conf)) {
		int m = raid_disks - data_disks;
		int rel;

		if (conf->dcl) {
			/* Declustered inverse: slots [0,k) are data, [k,g)
			 * parity; `stripe` already holds the row.  The group
			 * comes from the stripe identity itself.  `previous`
			 * (a previous-geometry stripe of a live reshape)
			 * selects the OLD map explicitly — race-free against
			 * frontier movement and correct for a g-changing
			 * reshape; previous==0 stays keyed by the device row,
			 * matching raidkm_dcl_geom_for_row's use on the
			 * forward/pdisk side. */
			struct dcl_geom *ge = previous ?
				READ_ONCE(conf->prev_dcl) : NULL;

			if (!ge)
				ge = raidkm_dcl_geom_for_row(conf, stripe);
			if (i >= (int)ge->k)
				return 0;	/* a parity slot */
			chunk_number = stripe * ((sector_t)ge->ngroups * ge->k) +
				       (sector_t)sh->dcl_group * ge->k + i;
			r_sector = chunk_number * sectors_per_chunk + chunk_offset;
			goto out_check;
		}
		rel = (i - sh->pd_idx + raid_disks) % raid_disks;

		if (rel < m)
			return 0;	/* a parity slot */
		i = rel - m;		/* logical data index */
		goto out_blocknr;
	}
	switch(conf->effective_level) {
	case 4: break;
	case 5:
		switch (algorithm) {
		case ALGORITHM_LEFT_ASYMMETRIC:
		case ALGORITHM_RIGHT_ASYMMETRIC:
			if (i > sh->pd_idx)
				i--;
			break;
		case ALGORITHM_LEFT_SYMMETRIC:
		case ALGORITHM_RIGHT_SYMMETRIC:
			if (i < sh->pd_idx)
				i += raid_disks;
			i -= (sh->pd_idx + 1);
			break;
		case ALGORITHM_PARITY_0:
			i -= 1;
			break;
		case ALGORITHM_PARITY_N:
			break;
		default:
			BUG();
		}
		break;
	case 6:
		if (i == sh->qd_idx)
			return 0; /* It is the Q disk */
		switch (algorithm) {
		case ALGORITHM_LEFT_ASYMMETRIC:
		case ALGORITHM_RIGHT_ASYMMETRIC:
		case ALGORITHM_ROTATING_ZERO_RESTART:
		case ALGORITHM_ROTATING_N_RESTART:
			if (sh->pd_idx == raid_disks-1)
				i--;	/* Q D D D P */
			else if (i > sh->pd_idx)
				i -= 2; /* D D P Q D */
			break;
		case ALGORITHM_LEFT_SYMMETRIC:
		case ALGORITHM_RIGHT_SYMMETRIC:
			if (sh->pd_idx == raid_disks-1)
				i--; /* Q D D D P */
			else {
				/* D D P Q D */
				if (i < sh->pd_idx)
					i += raid_disks;
				i -= (sh->pd_idx + 2);
			}
			break;
		case ALGORITHM_PARITY_0:
			i -= 2;
			break;
		case ALGORITHM_PARITY_N:
			break;
		case ALGORITHM_ROTATING_N_CONTINUE:
			/* Like left_symmetric, but P is before Q */
			if (sh->pd_idx == 0)
				i--;	/* P D D D Q */
			else {
				/* D D Q P D */
				if (i < sh->pd_idx)
					i += raid_disks;
				i -= (sh->pd_idx + 1);
			}
			break;
		case ALGORITHM_LEFT_ASYMMETRIC_6:
		case ALGORITHM_RIGHT_ASYMMETRIC_6:
			if (i > sh->pd_idx)
				i--;
			break;
		case ALGORITHM_LEFT_SYMMETRIC_6:
		case ALGORITHM_RIGHT_SYMMETRIC_6:
			if (i < sh->pd_idx)
				i += data_disks + 1;
			i -= (sh->pd_idx + 1);
			break;
		case ALGORITHM_PARITY_0_6:
			i -= 1;
			break;
		default:
			BUG();
		}
		break;
	}

out_blocknr:
	chunk_number = stripe * data_disks + i;
	r_sector = chunk_number * sectors_per_chunk + chunk_offset;

out_check:
	check = raid5_compute_sector(conf, r_sector,
				     previous, &dummy1, &sh2);
	if (check != sh->sector || dummy1 != dd_idx || sh2.pd_idx != sh->pd_idx
		|| sh2.qd_idx != sh->qd_idx) {
		pr_warn("md/raid:%s: compute_blocknr: map not correct\n",
			mdname(conf->mddev));
		return 0;
	}
	return r_sector;
}

/*
 * There are cases where we want handle_stripe_dirtying() and
 * schedule_reconstruction() to delay towrite to some dev of a stripe.
 *
 * This function checks whether we want to delay the towrite. Specifically,
 * we delay the towrite when:
 *
 *   1. degraded stripe has a non-overwrite to the missing dev, AND this
 *      stripe has data in journal (for other devices).
 *
 *      In this case, when reading data for the non-overwrite dev, it is
 *      necessary to handle complex rmw of write back cache (prexor with
 *      orig_page, and xor with page). To keep read path simple, we would
 *      like to flush data in journal to RAID disks first, so complex rmw
 *      is handled in the write patch (handle_stripe_dirtying).
 *
 *   2. when journal space is critical (R5C_LOG_CRITICAL=1)
 *
 *      It is important to be able to flush all stripes in raid5-cache.
 *      Therefore, we need reserve some space on the journal device for
 *      these flushes. If flush operation includes pending writes to the
 *      stripe, we need to reserve (conf->raid_disk + 1) pages per stripe
 *      for the flush out. If we exclude these pending writes from flush
 *      operation, we only need (conf->max_degraded + 1) pages per stripe.
 *      Therefore, excluding pending writes in these cases enables more
 *      efficient use of the journal device.
 *
 *      Note: To make sure the stripe makes progress, we only delay
 *      towrite for stripes with data already in journal (injournal > 0).
 *      When LOG_CRITICAL, stripes with injournal == 0 will be sent to
 *      no_space_stripes list.
 *
 *   3. during journal failure
 *      In journal failure, we try to flush all cached data to raid disks
 *      based on data in stripe cache. The array is read-only to upper
 *      layers, so we would skip all pending writes.
 *
 */
static inline bool delay_towrite(struct r5conf *conf,
				 struct r5dev *dev,
				 struct stripe_head_state *s)
{
	/* case 1 above */
	if (!test_bit(R5_OVERWRITE, &dev->flags) &&
	    !test_bit(R5_Insync, &dev->flags) && s->injournal)
		return true;
	/* case 2 above */
	if (test_bit(R5C_LOG_CRITICAL, &conf->cache_state) &&
	    s->injournal > 0)
		return true;
	/* case 3 above */
	if (s->log_failed && s->injournal)
		return true;
	return false;
}

/*
 * Stash mode: the hash of each block an RMW is about to change (written data
 * and every parity), taken while the cache still holds the old content --
 * before prexor and biodrain.  An RCW never read the old blocks: no hash.
 */
static void raidkm_stash_note_old(struct stripe_head *sh, bool rmw)
{
	int i;

	for (i = 0; i < sh->disks; i++) {
		struct r5dev *dev = &sh->dev[i];
		void *a;

		clear_bit(R5_StashOld, &dev->flags);
		if (!rmw || (!is_parity_disk(sh, i) && !dev->towrite) ||
		    !test_bit(R5_UPTODATE, &dev->flags) ||
		    test_bit(R5_Wantcompute, &dev->flags))
			continue;
		a = kmap_local_page(dev->page);
		dev->stash_old = raidkm_stash_hash((u8 *)a + dev->offset,
					   RAID5_STRIPE_SIZE(sh->raid_conf));
		kunmap_local(a);
		set_bit(R5_StashOld, &dev->flags);
	}
}

static void
schedule_reconstruction(struct stripe_head *sh, struct stripe_head_state *s,
			 int rcw, int expand)
{
	int i, pd_idx = sh->pd_idx, qd_idx = sh->qd_idx, disks = sh->disks;
	struct r5conf *conf = sh->raid_conf;
	int level = conf->effective_level;

	/* stash mode: an RMW has the old blocks in the cache right now --
	 * their hashes go in the record, so recovery can tell old from torn */
	if (unlikely(conf->stash))
		raidkm_stash_note_old(sh, !rcw);

	if (rcw) {
		/*
		 * In some cases, handle_stripe_dirtying initially decided to
		 * run rmw and allocates extra page for prexor. However, rcw is
		 * cheaper later on. We need to free the extra page now,
		 * because we won't be able to do that in ops_complete_prexor().
		 */
		r5c_release_extra_page(sh);

		for (i = disks; i--; ) {
			struct r5dev *dev = &sh->dev[i];

			if (dev->towrite && !delay_towrite(conf, dev, s)) {
				set_bit(R5_LOCKED, &dev->flags);
				set_bit(R5_Wantdrain, &dev->flags);
				if (!expand)
					clear_bit(R5_UPTODATE, &dev->flags);
				s->locked++;
			} else if (test_bit(R5_InJournal, &dev->flags)) {
				set_bit(R5_LOCKED, &dev->flags);
				s->locked++;
			}
		}
		/* if we are not expanding this is a proper write request, and
		 * there will be bios with new data to be drained into the
		 * stripe cache
		 */
		if (!expand) {
			if (!s->locked)
				/* False alarm, nothing to do */
				return;
			sh->reconstruct_state = reconstruct_state_drain_run;
			set_bit(STRIPE_OP_BIODRAIN, &s->ops_request);
		} else
			sh->reconstruct_state = reconstruct_state_run;

		set_bit(STRIPE_OP_RECONSTRUCT, &s->ops_request);

		if (s->locked + raidkm_sh_m(sh) == disks)
			if (!test_and_set_bit(STRIPE_FULL_WRITE, &sh->state))
				atomic_inc(&conf->pending_full_writes);
	} else {
		if (is_raidkm(conf)) {
			int p;

			/* RMW reads or computes every parity slot before the
			 * reconstruct, so assert all m, not just P+Q. */
			for (p = 0; p < raidkm_sh_m(sh); p++) {
				int pi = raidkm_parity_slot(sh, p);

				BUG_ON(!(test_bit(R5_UPTODATE, &sh->dev[pi].flags) ||
					 test_bit(R5_Wantcompute, &sh->dev[pi].flags)));
			}
		} else {
			BUG_ON(!(test_bit(R5_UPTODATE, &sh->dev[pd_idx].flags) ||
				test_bit(R5_Wantcompute, &sh->dev[pd_idx].flags)));
			BUG_ON(level == 6 &&
				(!(test_bit(R5_UPTODATE, &sh->dev[qd_idx].flags) ||
				   test_bit(R5_Wantcompute, &sh->dev[qd_idx].flags))));
		}

		for (i = disks; i--; ) {
			struct r5dev *dev = &sh->dev[i];
			if (is_parity_disk(sh, i))
				continue;

			if (dev->towrite &&
			    (test_bit(R5_UPTODATE, &dev->flags) ||
			     test_bit(R5_Wantcompute, &dev->flags))) {
				set_bit(R5_Wantdrain, &dev->flags);
				set_bit(R5_LOCKED, &dev->flags);
				clear_bit(R5_UPTODATE, &dev->flags);
				s->locked++;
			} else if (test_bit(R5_InJournal, &dev->flags)) {
				set_bit(R5_LOCKED, &dev->flags);
				s->locked++;
			}
		}
		if (!s->locked)
			/* False alarm - nothing to do */
			return;
		sh->reconstruct_state = reconstruct_state_prexor_drain_run;
		set_bit(STRIPE_OP_PREXOR, &s->ops_request);
		set_bit(STRIPE_OP_BIODRAIN, &s->ops_request);
		set_bit(STRIPE_OP_RECONSTRUCT, &s->ops_request);
	}

	/* keep the parity disk(s) locked while asynchronous operations
	 * are in flight
	 */
	set_bit(R5_LOCKED, &sh->dev[pd_idx].flags);
	clear_bit(R5_UPTODATE, &sh->dev[pd_idx].flags);
	s->locked++;

	if (level == 6) {
		int p, j;
		/* raidkm m > 2: lock the intermediate parity slots too.
		 * Empty loop for stock raid6 (qd_idx == pd_idx + 1). */
		for_each_intermediate_parity(sh, p, j) {
			set_bit(R5_LOCKED, &sh->dev[p].flags);
			clear_bit(R5_UPTODATE, &sh->dev[p].flags);
			s->locked++;
		}
		set_bit(R5_LOCKED, &sh->dev[qd_idx].flags);
		clear_bit(R5_UPTODATE, &sh->dev[qd_idx].flags);
		s->locked++;
	}

	if (raid5_has_ppl(sh->raid_conf) && sh->ppl_pages[0] &&
	    test_bit(STRIPE_OP_BIODRAIN, &s->ops_request) &&
	    !test_bit(STRIPE_FULL_WRITE, &sh->state) &&
	    test_bit(R5_Insync, &sh->dev[pd_idx].flags))
		set_bit(STRIPE_OP_PARTIAL_PARITY, &s->ops_request);

	pr_debug("%s: stripe %llu locked: %d ops_request: %lx\n",
		__func__, (unsigned long long)sh->sector,
		s->locked, s->ops_request);
}

/*
 * A discard is done with @sh and took it out of the hash (stripe_lock held):
 * whoever still holds it from before must get the sector's stripe again
 * (raid5_get_active_stripe) instead of joining this one
 * (stripe_bio_overlaps()).  Only the discard's clean event unhashes a stripe
 * in use.
 */
static bool raidkm_stripe_gone(struct stripe_head *sh)
{
	return hlist_unhashed(&sh->hash);
}

static bool stripe_bio_overlaps(struct stripe_head *sh, struct bio *bi,
				int dd_idx, int forwrite)
{
	struct r5conf *conf = sh->raid_conf;
	struct bio **bip;

	pr_debug("checking bi b#%llu to stripe s#%llu\n",
		 bi->bi_iter.bi_sector, sh->sector);

	/* Don't allow new IO added to stripes in batch list */
	if (sh->batch_head)
		return true;

	/*
	 * A row rebuild owns this stripe's whole chunk: it is about to write
	 * the rebuilding member's copy of it from decoded data, and a write
	 * landing in between would either be lost under that copy or race it.
	 * Bounce it the way an overlapping write is bounced — the caller waits
	 * on R5_Overlap and retries, and the rebuild wakes it when the chunk
	 * is done.  Reads are unaffected: they reconstruct from the survivors
	 * exactly as they do while the member is missing.
	 *
	 * With native checksum on, a READ is not passive: its member reads
	 * come back R5_CsumPending, the shard worker verifies them, and a
	 * mismatch turns into a heal REWRITE (R5_IntegrityHeal) that
	 * handle_stripe issues internally — never through this function, so
	 * the write bounce above would not catch it.  That rewrite would land
	 * in the middle of the rebuild's survivor reads.  So bounce reads too
	 * while a rebuild owns the chunk: they wait one chunk and retry.
	 *
	 * A row resync or check (STRIPE_ROW_SYNC_RD) bounces reads whatever
	 * the checksum setting: it may rewrite the row's parity underneath the
	 * cache and drops the cached parity pages when it does, which is only
	 * safe while nothing else is using the stripe.  That array is healthy,
	 * so its reads go to the members directly and seldom come here.
	 */
	if ((forwrite || conf->csum ||
	     test_bit(STRIPE_ROW_SYNC_RD, &sh->state)) &&
	    test_bit(STRIPE_ROW_SYNC, &sh->state))
		return true;

	/*
	 * A discard is on the stripe: nothing joins it until the discard is
	 * done.  handle_stripe_clean_event() then takes the stripe out of the
	 * hash with whatever joined still on it, which goes on unhashed: the
	 * next discard of the row gets a new stripe of the same sector and
	 * does not wait for it, a row write's walk (raidkm_row_write_lock)
	 * does not see it, and any write gets a new stripe next to it.  Found
	 * 11-05 (rowmap T18 at 120 s): a write that joined stored its CRCs
	 * and wrote while the next discard trimmed the same blocks, three
	 * mismatches and bad blocks per stripe; under a row write the joined
	 * read-modify-write builds parity from the half-written row, and with
	 * native CRCs a read's mismatch there heals with old data.  The clean
	 * event takes the stripe out of the hash and then clears
	 * STRIPE_DISCARD under stripe_lock and wakes R5_Overlap, so a bounce
	 * here is woken, and a caller that sees the flag clear sees the
	 * stripe unhashed (raidkm_stripe_gone()).
	 */
	if ((forwrite || conf->csum) && test_bit(STRIPE_DISCARD, &sh->state))
		return true;

	if (forwrite)
		bip = &sh->dev[dd_idx].towrite;
	else
		bip = &sh->dev[dd_idx].toread;

	while (*bip && (*bip)->bi_iter.bi_sector < bi->bi_iter.bi_sector) {
		if (bio_end_sector(*bip) > bi->bi_iter.bi_sector)
			return true;
		bip = &(*bip)->bi_next;
	}

	if (*bip && (*bip)->bi_iter.bi_sector < bio_end_sector(bi))
		return true;

	if (forwrite && raid5_has_ppl(conf)) {
		/*
		 * With PPL only writes to consecutive data chunks within a
		 * stripe are allowed because for a single stripe_head we can
		 * only have one PPL entry at a time, which describes one data
		 * range. Not really an overlap, but R5_Overlap can be
		 * used to handle this.
		 */
		sector_t sector;
		sector_t first = 0;
		sector_t last = 0;
		int count = 0;
		int i;

		for (i = 0; i < sh->disks; i++) {
			if (i != sh->pd_idx &&
			    (i == dd_idx || sh->dev[i].towrite)) {
				sector = sh->dev[i].sector;
				if (count == 0 || sector < first)
					first = sector;
				if (sector > last)
					last = sector;
				count++;
			}
		}

		if (first + conf->chunk_sectors * (count - 1) != last)
			return true;
	}

	return false;
}

/*
 * Link @bi into @sh's device @dd_idx.  Called and returns with
 * sh->stripe_lock held.  True = the first write to that device, which the
 * caller hands to raidkm_stripe_bitmap_start once every bio of its request
 * is linked.
 */
static bool __add_stripe_bio(struct stripe_head *sh, struct bio *bi,
			     int dd_idx, int forwrite, int previous)
{
	struct r5conf *conf = sh->raid_conf;
	struct bio **bip;
	bool firstwrite = false;

	if (forwrite) {
		bip = &sh->dev[dd_idx].towrite;
		if (!*bip)
			firstwrite = true;
	} else {
		bip = &sh->dev[dd_idx].toread;
	}

	while (*bip && (*bip)->bi_iter.bi_sector < bi->bi_iter.bi_sector)
		bip = &(*bip)->bi_next;

	if (!forwrite || previous)
		clear_bit(STRIPE_BATCH_READY, &sh->state);

	BUG_ON(*bip && bi->bi_next && (*bip) != bi->bi_next);
	if (*bip)
		bi->bi_next = *bip;
	*bip = bi;
	bio_inc_remaining(bi);
	md_write_inc(conf->mddev, bi);

	if (forwrite) {
		/* check if page is covered */
		sector_t sector = sh->dev[dd_idx].sector;
		for (bi=sh->dev[dd_idx].towrite;
		     sector < sh->dev[dd_idx].sector + RAID5_STRIPE_SECTORS(conf) &&
			     bi && bi->bi_iter.bi_sector <= sector;
		     bi = r5_next_bio(conf, bi, sh->dev[dd_idx].sector)) {
			if (bio_end_sector(bi) >= sector)
				sector = bio_end_sector(bi);
		}
		if (sector >= sh->dev[dd_idx].sector + RAID5_STRIPE_SECTORS(conf)) {
			if (!test_and_set_bit(R5_OVERWRITE, &sh->dev[dd_idx].flags))
				sh->overwrite_disks++;
		}
	}

	pr_debug("added bi b#%llu to stripe s#%llu, disk %d, logical %llu\n",
		 (*bip)->bi_iter.bi_sector, sh->sector, dd_idx,
		 sh->dev[dd_idx].sector);

	return firstwrite;
}

/*
 * The write-intent bitmap for @nfirst first writes to @sh's devices, called
 * with sh->stripe_lock held once the request's bios are all linked.
 *
 * Where md core counts writes in the bitmap (RAIDKM_MD_COUNTS_BITMAP: once
 * per bio, before it gets here -- md_clone_bio -> raidkm_bitmap_sector, as
 * upstream raid5 since cd5fc6533818), the stripe only has to wait for the
 * bits to reach the disk before its member writes go out.
 *
 * Where it does not (an md core from before that rework), the stripe path
 * counts them, one per device, and must drop the lock for bitmap_startwrite
 * -- but only here, after every link.  It used to drop it in
 * __add_stripe_bio, device by device, inside add_all_stripe_bios: after the
 * overlap checks and between the links.  A bio for a device not yet linked
 * could then pass its own check and go in first: two bios on one page, and
 * the clean event (r5_next_bio stops at a bio running past the page) never
 * completed the small one behind a full-stripe write.  STRIPE_BITMAP_PENDING
 * keeps the stripe out of a batch meanwhile; if several requests race here
 * they all set it, and only the first to finish bitmap_startwrite sets
 * STRIPE_BIT_DELAY -- once the stripe is in a batch, STRIPE_BIT_DELAY cannot
 * change any more.
 */
static void raidkm_stripe_bitmap_start(struct r5conf *conf,
				       struct stripe_head *sh, int nfirst)
	__must_hold(&sh->stripe_lock)
{
	if (!conf->mddev->bitmap || !nfirst)
		return;
#ifndef RAIDKM_MD_COUNTS_BITMAP
	set_bit(STRIPE_BITMAP_PENDING, &sh->state);
	spin_unlock_irq(&sh->stripe_lock);
	while (nfirst--)	/* one per device: the clean event ends each */
		raidkm_bitmap_startwrite(conf->mddev, sh->sector,
					 RAID5_STRIPE_SECTORS(conf));
	spin_lock_irq(&sh->stripe_lock);
	clear_bit(STRIPE_BITMAP_PENDING, &sh->state);
#endif
	if (!sh->batch_head) {
		sh->bm_seq = conf->seq_flush+1;
		set_bit(STRIPE_BIT_DELAY, &sh->state);
	}
}

/* ... and its end, for one device of @sh whose writes are returned */
static inline void raidkm_stripe_bitmap_end(struct r5conf *conf,
					    struct stripe_head *sh)
{
#ifndef RAIDKM_MD_COUNTS_BITMAP
	if (conf->mddev->bitmap)
		raidkm_bitmap_endwrite(conf->mddev, sh->sector,
				       RAID5_STRIPE_SECTORS(conf),
				       !test_bit(STRIPE_DEGRADED, &sh->state));
#endif
}

/*
 * Each stripe/dev can have one or more bios attached.
 * toread/towrite point to the first in a chain.
 * The bi_next chain must be in order.
 */
static bool add_stripe_bio(struct stripe_head *sh, struct bio *bi,
			   int dd_idx, int forwrite, int previous)
{
	spin_lock_irq(&sh->stripe_lock);

	if (raidkm_stripe_gone(sh)) {
		spin_unlock_irq(&sh->stripe_lock);
		return false;
	}
	if (stripe_bio_overlaps(sh, bi, dd_idx, forwrite)) {
		set_bit(R5_Overlap, &sh->dev[dd_idx].flags);
		spin_unlock_irq(&sh->stripe_lock);
		return false;
	}

	raidkm_stripe_bitmap_start(sh->raid_conf, sh,
				   __add_stripe_bio(sh, bi, dd_idx, forwrite,
						    previous));
	if (forwrite && sh->raid_conf->rowmap)
		raidkm_rowmap_stripe_start(sh->raid_conf, sh);
	spin_unlock_irq(&sh->stripe_lock);
	return true;
}

static void end_reshape(struct r5conf *conf);

static void stripe_set_idx(sector_t stripe, struct r5conf *conf, int previous,
			    struct stripe_head *sh)
{
	unsigned int sectors_per_chunk =
		previous ? conf->prev_chunk_sectors : conf->chunk_sectors;
	int dd_idx;
	int chunk_offset = sector_div(stripe, sectors_per_chunk);
	int disks = previous ? conf->previous_raid_disks : conf->raid_disks;

	if (conf->dcl) {
		/* Declustered: parity is at the group tail — pd/qd are the
		 * same for every stripe and don't depend on the sector.  An
		 * un-migrated-region stripe of a g-changing reshape carries
		 * the OLD group's k and width (matching init_stripe's
		 * sh->disks choice). */
		struct dcl_geom *ge = previous ? READ_ONCE(conf->prev_dcl)
					       : NULL;

		if (!ge)
			ge = conf->dcl;
		sh->pd_idx = ge->k;
		sh->qd_idx = ge->g - 1;
		sh->ddf_layout = 0;
		return;
	}
	raid5_compute_sector(conf,
			     stripe * (disks - (previous ? conf->prev_m : conf->m))
			     *sectors_per_chunk + chunk_offset,
			     previous,
			     &dd_idx, sh);
}

static void
handle_failed_stripe(struct r5conf *conf, struct stripe_head *sh,
		     struct stripe_head_state *s, int disks)
{
	int i;
	BUG_ON(sh->batch_head);
	for (i = disks; i--; ) {
		struct bio *bi;
		bool bitmap_end = false;

		if (test_bit(R5_ReadError, &sh->dev[i].flags)) {
			struct md_rdev *rdev =
				conf->disks[raidkm_sh_pdisk(conf, sh, i)].rdev;

			if (rdev && test_bit(In_sync, &rdev->flags) &&
			    !test_bit(Faulty, &rdev->flags))
				atomic_inc(&rdev->nr_pending);
			else
				rdev = NULL;
			if (rdev) {
				if (!rk_set_badblocks(
					    rdev,
					    sh->sector,
					    RAID5_STRIPE_SECTORS(conf), 0))
					md_error(conf->mddev, rdev);
				rdev_dec_pending(rdev, conf->mddev);
			}
		}
		spin_lock_irq(&sh->stripe_lock);
		/* fail all writes first */
		bi = sh->dev[i].towrite;
		sh->dev[i].towrite = NULL;
		sh->overwrite_disks = 0;
		spin_unlock_irq(&sh->stripe_lock);
		if (bi)
			bitmap_end = true;

		log_stripe_write_finished(sh);

		if (test_and_clear_bit(R5_Overlap, &sh->dev[i].flags))
			wake_up_bit(&sh->dev[i].flags, R5_Overlap);

		while (bi && bi->bi_iter.bi_sector <
			sh->dev[i].sector + RAID5_STRIPE_SECTORS(conf)) {
			struct bio *nextbi = r5_next_bio(conf, bi, sh->dev[i].sector);

			md_write_end(conf->mddev);
			bio_io_error(bi);
			bi = nextbi;
		}
		if (bitmap_end)
			raidkm_stripe_bitmap_end(conf, sh);
		bitmap_end = false;
		/* and fail all 'written' */
		bi = sh->dev[i].written;
		sh->dev[i].written = NULL;
		/* a failed write leaves a listed block listed */
		clear_bit(R5_LostClear, &sh->dev[i].flags);
		/* a discard waits for written to clear (make_discard_request) */
		if (bi && test_and_clear_bit(R5_Overlap, &sh->dev[i].flags))
			wake_up_bit(&sh->dev[i].flags, R5_Overlap);
		if (test_and_clear_bit(R5_SkipCopy, &sh->dev[i].flags)) {
			WARN_ON(test_bit(R5_UPTODATE, &sh->dev[i].flags));
			sh->dev[i].page = sh->dev[i].orig_page;
		}

		if (bi)
			bitmap_end = true;
		while (bi && bi->bi_iter.bi_sector <
		       sh->dev[i].sector + RAID5_STRIPE_SECTORS(conf)) {
			struct bio *bi2 = r5_next_bio(conf, bi, sh->dev[i].sector);

			md_write_end(conf->mddev);
			bio_io_error(bi);
			bi = bi2;
		}

		/* fail any reads if this device is non-operational and
		 * the data has not reached the cache yet.
		 */
		if (!test_bit(R5_Wantfill, &sh->dev[i].flags) &&
		    s->failed > raidkm_sh_m(sh) &&
		    (!test_bit(R5_Insync, &sh->dev[i].flags) ||
		      test_bit(R5_ReadError, &sh->dev[i].flags))) {
			spin_lock_irq(&sh->stripe_lock);
			bi = sh->dev[i].toread;
			sh->dev[i].toread = NULL;
			spin_unlock_irq(&sh->stripe_lock);
			if (test_and_clear_bit(R5_Overlap, &sh->dev[i].flags))
				wake_up_bit(&sh->dev[i].flags, R5_Overlap);
			if (bi)
				s->to_read--;
			while (bi && bi->bi_iter.bi_sector <
			       sh->dev[i].sector + RAID5_STRIPE_SECTORS(conf)) {
				struct bio *nextbi =
					r5_next_bio(conf, bi, sh->dev[i].sector);

				bio_io_error(bi);
				bi = nextbi;
			}
		}
		if (bitmap_end)
			raidkm_stripe_bitmap_end(conf, sh);
		/* If we were in the middle of a write the parity block might
		 * still be locked - so just clear all R5_LOCKED flags
		 */
		clear_bit(R5_LOCKED, &sh->dev[i].flags);
	}
	/* the discard failed with the writes: the stripe stays in the hash,
	 * and what bounced off the discard (stripe_bio_overlaps) may join
	 * now.  The flag under stripe_lock, then the wake-up, as the clean
	 * event does */
	if (test_bit(STRIPE_DISCARD, &sh->state)) {
		spin_lock_irq(&sh->stripe_lock);
		clear_bit(STRIPE_DISCARD, &sh->state);
		spin_unlock_irq(&sh->stripe_lock);
		for (i = disks; i--; )
			if (test_and_clear_bit(R5_Overlap, &sh->dev[i].flags))
				wake_up_bit(&sh->dev[i].flags, R5_Overlap);
	}
	s->to_write = 0;
	s->written = 0;

	if (test_and_clear_bit(STRIPE_FULL_WRITE, &sh->state))
		if (atomic_dec_and_test(&conf->pending_full_writes))
			md_wakeup_thread(conf->mddev->thread);
}

static void
handle_failed_sync(struct r5conf *conf, struct stripe_head *sh,
		   struct stripe_head_state *s)
{
	int abort = 0;
	int i;

	BUG_ON(sh->batch_head);
	clear_bit(STRIPE_SYNCING, &sh->state);
	if (test_and_clear_bit(R5_Overlap, &sh->dev[sh->pd_idx].flags))
		wake_up_bit(&sh->dev[sh->pd_idx].flags, R5_Overlap);
	s->syncing = 0;
	s->replacing = 0;
	/* There is nothing more to do for sync/check/repair.
	 * Don't even need to abort as that is handled elsewhere
	 * if needed, and not always wanted e.g. if there is a known
	 * bad block here.
	 * For recover/replace we need to record a bad block on all
	 * non-sync devices, or abort the recovery
	 */
	if (test_bit(MD_RECOVERY_RECOVER, &conf->mddev->recovery)) {
		/* During recovery devices cannot be removed, so
		 * locking and refcounting of rdevs is not needed
		 */
		for (i = 0; i < conf->raid_disks; i++) {
			struct md_rdev *rdev = conf->disks[i].rdev;

			if (rdev
			    && !test_bit(Faulty, &rdev->flags)
			    && !test_bit(In_sync, &rdev->flags)
			    && !rk_set_badblocks(rdev, sh->sector,
						   RAID5_STRIPE_SECTORS(conf), 0))
				abort = 1;
			rdev = conf->disks[i].replacement;

			if (rdev
			    && !test_bit(Faulty, &rdev->flags)
			    && !test_bit(In_sync, &rdev->flags)
			    && !rk_set_badblocks(rdev, sh->sector,
						   RAID5_STRIPE_SECTORS(conf), 0))
				abort = 1;
		}
		if (abort)
			raidkm_recovery_disabled_snapshot(conf, conf->mddev);
	}
	/*
	 * Declustered population: the address being populated cannot be
	 * reconstructed — more members failed here than parity covers, on top
	 * of the one being rebuilt.  This completion never reaches
	 * raidkm_dcl_pop_done(), so the mark can never pass it: left alone,
	 * population would wait for it forever (raidkm_dcl_pop_admit) or, as it
	 * once did, re-scan forever.  Feeding the mark instead would publish a
	 * spare block nobody wrote.  So stop: pause population (raid5d will not
	 * re-request it) and end this pass.  The next pass that starts — an
	 * explicit repair, or the resume at assemble — IS the retry and lifts
	 * the pause (raidkm_dcl_populate_request); if the address still fails,
	 * this pauses it again.  Reads of it keep failing as they did before
	 * population started.
	 */
	if (conf->dcl && READ_ONCE(conf->reb_pop) >= 0 &&
	    test_bit(MD_RECOVERY_REQUESTED, &conf->mddev->recovery) &&
	    !test_bit(MD_RECOVERY_RECOVER, &conf->mddev->recovery) &&
	    raidkm_dcl_pop_slot(conf, sh) >= 0) {
		WRITE_ONCE(conf->reb_fail_sector, sh->sector);	/* sysfs only */
		WRITE_ONCE(conf->reb_pop_stuck, true);
		pr_err_ratelimited("md/raid:%s: declustered: population cannot reconstruct sector %llu — more members failed there than parity covers, so that data is lost; population paused (a repair retries it, which helps only if the failure was transient)\n",
				   mdname(conf->mddev),
				   (unsigned long long)sh->sector);
		abort = 1;	/* ok = 0: INTR ends the pass */
	}
	raidkm_done_sync(conf->mddev, RAID5_STRIPE_SECTORS(conf), !abort);
}

static int want_replace(struct stripe_head *sh, int disk_idx)
{
	struct md_rdev *rdev;
	int rv = 0;

	rdev = sh->raid_conf->disks[raidkm_sh_pdisk(sh->raid_conf, sh,
						    disk_idx)].replacement;
	if (rdev
	    && !test_bit(Faulty, &rdev->flags)
	    && !test_bit(In_sync, &rdev->flags)
	    && (rdev->recovery_offset <= sh->sector
		|| rdev->mddev->recovery_cp <= sh->sector))
		rv = 1;
	return rv;
}

static int need_this_block(struct stripe_head *sh, struct stripe_head_state *s,
			   int disk_idx, int disks)
{
	struct r5dev *dev = &sh->dev[disk_idx];
	struct r5dev *fdev[2] = { &sh->dev[s->failed_num[0]],
				  &sh->dev[s->failed_num[1]] };
	int i;
	bool force_rcw = (sh->raid_conf->rmw_level == PARITY_DISABLE_RMW) ||
			 raidkm_rowmap_force_rcw(sh->raid_conf, sh->sector);


	if (test_bit(R5_LOCKED, &dev->flags) ||
	    test_bit(R5_UPTODATE, &dev->flags))
		/* No point reading this as we already have it or have
		 * decided to get it.
		 */
		return 0;

	/*
	 * Defer ANY fill of this slot while a skip_copy write is draining.
	 * skip_copy (conf->skip_copy, default-on in md-kmec) borrows the write
	 * bio's page as dev->page and deliberately leaves the block !UPTODATE --
	 * the aliased page is not a writable stripe-cache slot and is handed back
	 * to dev->orig_page in handle_stripe_clean_event().  Scheduling a disk
	 * read (or a compute) into that aliased page would (a) clobber the
	 * write's source page and (b) set R5_UPTODATE on a R5_SkipCopy block,
	 * tripping the SkipCopy/UPTODATE invariant WARN_ON in
	 * handle_stripe_clean_event() and ops_run_io().
	 *
	 * This must NOT be conditioned on dev->toread (as it originally was):
	 * on a degraded array this slot is also read as a reconstruction
	 * SOURCE for some other slot's toread ("if we want to read from a
	 * failed device ... read every other device" below), and as a
	 * pre-read source for degraded RMW/RCW.  In that window -- member
	 * write completed (R5_LOCKED cleared) but clean_event still deferred
	 * behind a parity gate under fault churn -- the toread-only guard let
	 * the survivor read clobber the aliased page and mark it UPTODATE;
	 * the next write on the stripe then computed parity from the
	 * clobbered "current data" without re-reading disk.  Observed as fio
	 * verify EILSEQ + residual scrub mismatch_cnt under the m-parity
	 * degraded concurrency stress (m=6/8, 2026-07-29); vanishes with
	 * skip_copy=0.  Sibling of upstream 52e4324935be, which defers the
	 * raid6 2-failure compute when the other target is R5_LOCKED.
	 *
	 * Returning 0 keeps the dependent request pending; the write's
	 * clean_event restores dev->page and clears R5_SkipCopy, after which
	 * the read fetches the just-committed data from disk (correct
	 * read-after-write).  No deadlock: R5_SkipCopy always clears once the
	 * in-flight write resolves -- handle_stripe_clean_event() on success,
	 * handle_failed_stripe() on member failure -- and both re-handle the
	 * stripe.  Reachable with native checksums (retry_aligned_read
	 * re-drives aligned reads through the stripe cache) and on any
	 * degraded array carrying concurrent reads and writes.
	 */
	if (test_bit(R5_SkipCopy, &dev->flags))
		return 0;

	if (dev->toread ||
	    (dev->towrite && !test_bit(R5_OVERWRITE, &dev->flags)))
		/* We need this block to directly satisfy a request */
		return 1;

	if (s->syncing || s->expanding ||
	    (s->replacing && want_replace(sh, disk_idx)))
		/* When syncing, or expanding we read everything.
		 * When replacing, we need the replaced block.
		 */
		return 1;

	/* If we want to read from a failed device, then we need to actually
	 * read every other device.  raidkm m > 2 can have up to RAIDKM_MAX_M
	 * failed slots, and analyse_stripe records them high-slot-first — so a
	 * failed DATA slot being read can sit at failed_num[2] behind a failed
	 * parity slot.  Check all failed slots, not just the first two, or the
	 * survivors never get scheduled for read and the stripe deadlocks. */
	for (i = 0; i < s->failed && i < RAIDKM_MAX_M; i++)
		if (sh->dev[s->failed_num[i]].toread)
			return 1;

	/* Sometimes neither read-modify-write nor reconstruct-write
	 * cycles can work.  In those cases we read every block we
	 * can.  Then the parity-update is certain to have enough to
	 * work with.
	 * This can only be a problem when we need to write something,
	 * and some device has failed.  If either of those tests
	 * fail we need look no further.
	 */
	if (!s->failed || !s->to_write)
		return 0;

	if (is_raidkm(sh->raid_conf) && s->failed >= 2) {
		/*
		 * Degraded write on a raidkm array with >= 2 failures.  To
		 * recompute parity we need every data slot's current value, so
		 * any failed DATA slot that isn't being fully overwritten must
		 * be reconstructed, which in turn needs k surviving slots read
		 * as decode sources.  The raid6 fallback below is built for P+Q
		 * (it only inspects failed_num[0..1] and feeds a P/Q compute),
		 * which can't express raidkm's generic decode — so it fails to
		 * schedule the survivor reads (and, for > 2 failures, to flag
		 * the 3rd+ failed data slot) and the writer wedges or, when the
		 * decode runs short of sources, silently corrupts the stripe.
		 * Handle >= 2 failures generically here for every raidkm m
		 * (including m == 2), ahead of the PREREAD_ACTIVE gate so the
		 * sources are actually fetched.  1 failure stays on the stock
		 * raid6 compute path.
		 */
		bool overwriting = dev->towrite &&
				   test_bit(R5_OVERWRITE, &dev->flags);
		bool need_data_reconstruct = false;
		int j;

		/*
		 * Only force survivor reads when a failed DATA slot actually
		 * has to be rebuilt — i.e. it is not being fully overwritten,
		 * so its old contents are still needed for the parity encode.
		 * If only parity slots failed (or every failed data slot is
		 * fully overwritten) there is nothing to reconstruct: the
		 * reconstruct-write path encodes fresh parity from the new data
		 * and writes the surviving parity.  Forcing a read here in that
		 * case would lock a surviving parity slot, block
		 * schedule_reconstruction (which needs s->locked == 0), and
		 * spin the stripe forever.
		 */
		for (j = 0; j < s->failed && j < RAIDKM_MAX_M; j++) {
			int fn = s->failed_num[j];

			if (!is_parity_disk(sh, fn) &&
			    !(sh->dev[fn].towrite &&
			      test_bit(R5_OVERWRITE, &sh->dev[fn].flags))) {
				need_data_reconstruct = true;
				break;
			}
		}
		if (!need_data_reconstruct)
			return 0;

		/* A surviving source we don't have: read its current (pre-write)
		 * value.  Read it even when this slot is itself being fully
		 * overwritten — the failed data slot is decoded from k surviving
		 * slots, and if too few parity survive (small m, or many failed
		 * parity) the overwritten data survivors are needed to reach k.
		 * Their OLD value is the decode source; the biodrain that
		 * installs the NEW data runs only after the decode completes
		 * (held off by the defer in handle_stripe_dirtying), so reading
		 * here is safe. */
		if (test_bit(R5_Insync, &dev->flags))
			return 1;
		/* a failed DATA slot whose old contents we still need (it is
		 * not being fully overwritten): reconstruct it — fetch_block
		 * decodes it once the survivors are in */
		if (!test_bit(R5_Insync, &dev->flags) &&
		    !is_parity_disk(sh, disk_idx) && !overwriting)
			return 1;
		/* failed parity, or a slot being fully overwritten: nothing */
		return 0;
	}

	if (test_bit(R5_Insync, &dev->flags) &&
	    !test_bit(STRIPE_PREREAD_ACTIVE, &sh->state))
		/* Pre-reads at not permitted until after short delay
		 * to gather multiple requests.  However if this
		 * device is no Insync, the block could only be computed
		 * and there is no need to delay that.
		 */
		return 0;

	for (i = 0; i < s->failed && i < 2; i++) {
		if (fdev[i]->towrite &&
		    !test_bit(R5_UPTODATE, &fdev[i]->flags) &&
		    !test_bit(R5_OVERWRITE, &fdev[i]->flags))
			/* If we have a partial write to a failed
			 * device, then we will need to reconstruct
			 * the content of that device, so all other
			 * devices must be read.
			 */
			return 1;

		if (s->failed >= 2 &&
		    (fdev[i]->towrite ||
		     s->failed_num[i] == sh->pd_idx ||
		     s->failed_num[i] == sh->qd_idx) &&
		    !test_bit(R5_UPTODATE, &fdev[i]->flags))
			/* In max degraded raid6, If the failed disk is P, Q,
			 * or we want to read the failed disk, we need to do
			 * reconstruct-write.
			 */
			force_rcw = true;
	}

	/* If we are forced to do a reconstruct-write, because parity
	 * cannot be trusted and we are currently recovering it, there
	 * is extra need to be careful.
	 * If one of the devices that we would need to read, because
	 * it is not being overwritten (and maybe not written at all)
	 * is missing/faulty, then we need to read everything we can.
	 */
	if (!force_rcw &&
	    sh->sector < sh->raid_conf->mddev->recovery_cp)
		/* reconstruct-write isn't being forced */
		return 0;
	for (i = 0; i < s->failed && i < 2; i++) {
		if (s->failed_num[i] != sh->pd_idx &&
		    s->failed_num[i] != sh->qd_idx &&
		    !test_bit(R5_UPTODATE, &fdev[i]->flags) &&
		    !test_bit(R5_OVERWRITE, &fdev[i]->flags))
			return 1;
	}

	return 0;
}

/* fetch_block - checks the given member device to see if its data needs
 * to be read or computed to satisfy a request.
 *
 * Returns 1 when no more member devices need to be checked, otherwise returns
 * 0 to tell the loop in handle_stripe_fill to continue
 */
static int fetch_block(struct stripe_head *sh, struct stripe_head_state *s,
		       int disk_idx, int disks)
{
	struct r5dev *dev = &sh->dev[disk_idx];

	/* is the data in this block needed, and can we get it? */
	if (need_this_block(sh, s, disk_idx, disks)) {
		/* we would like to get this block, possibly by computing it,
		 * otherwise read it if the backing disk is insync
		 */
		BUG_ON(test_bit(R5_Wantcompute, &dev->flags));
		BUG_ON(test_bit(R5_Wantread, &dev->flags));
		BUG_ON(sh->batch_head);

		if (is_raidkm(sh->raid_conf)) {
			/*
			 * raid_km redesign (Phase 6): generic RS decode.  If the
			 * needed block is on a failed disk and all surviving
			 * slots are now uptodate, reconstruct every missing slot
			 * in one ops_run_compute_km pass.  Otherwise read this
			 * block if it is an available (Insync) survivor; if it's
			 * a failed block whose survivors aren't all in yet, wait
			 * — the survivor reads are scheduled by other fetch_block
			 * calls (need_this_block returns 1 for them once we want
			 * to read from a failed device).
			 */
			if (!test_bit(R5_Insync, &dev->flags) && s->failed &&
			    s->failed <= raidkm_sh_m(sh)) {
				int k = disks - raidkm_sh_m(sh);
				int t = -1, t2 = -1, cnt = 0, j;
				int avail = 0;

				/* Generic RS decode needs k independent survivors to
				 * invert the generator matrix.  Count the actual decode
				 * sources — slots that are UPTODATE and not themselves
				 * awaiting compute (s->uptodate can't be used: it is
				 * inflated by blocks this same handle_stripe pass has
				 * just flagged Wantcompute or queued to write).  If
				 * fewer than k are in yet, fall through and read the
				 * survivors; a later pass computes once enough arrive. */
				for (j = 0; j < disks; j++)
					if (test_bit(R5_UPTODATE, &sh->dev[j].flags) &&
					    !test_bit(R5_Wantcompute, &sh->dev[j].flags))
						avail++;

				if (avail >= k) {
					unsigned long pmask = 0;	/* parity slots wanting decode */
					bool all_data;

					/* Reconstruct the FAILED data slots only.  A slot that
					 * is merely not cached yet, on an in-sync member, is
					 * read from disk (its own fetch_block call schedules
					 * that when the stripe needs it), as stock raid5/6
					 * does.  Decoding it here instead gives the same bytes
					 * while parity is right, but makes a readable block
					 * depend on parity: where parity is not right -- never
					 * synced (--assume-clean, ahead of resync) or silently
					 * corrupt -- one failure in the stripe would turn every
					 * uncached neighbour into garbage and cache it as
					 * UPTODATE, where later parity is computed from it.
					 * Disk is the source of truth for a readable block;
					 * parity is for the ones that are not.
					 *
					 * Reconstruct missing DATA slots (a read never needs
					 * parity, and reconstructing a parity slot on a truly
					 * failed disk would leave it awaiting a write-back that
					 * can't happen and wedge the stripe).
					 *
					 * EXCEPTION: an m == 2 SCRUB of a silently-corrupt
					 * parity block.  m == 2 uses the stock raid6 scrub/heal
					 * path, which can only rewrite the parity once it is
					 * UPTODATE -- so, unlike m > 2 (which re-encodes and
					 * rewrites corrupt parity in ops_run_check_pq), it relies
					 * on fetch_block reconstructing the failed parity here,
					 * exactly as stock raid6's fetch_block does.  Without it
					 * the corrupt parity is never rebuilt and handle_stripe's
					 * compute_result WARNs "disk not up to date" and skips the
					 * heal.  Reconstruct only for a recoverable read error on
					 * a LIVE disk, so the corrected parity can be written back
					 * (the R5_ReadError rewrite in handle_stripe then heals
					 * it). */
					for (j = disks; j--; ) {
						if (is_parity_disk(sh, j)) {
							struct md_rdev *prdev =
								sh->raid_conf->disks[raidkm_sh_pdisk(
									sh->raid_conf, sh, j)].rdev;

							if (raidkm_sh_m(sh) != 2 || !s->syncing ||
							    !test_bit(R5_ReadError, &sh->dev[j].flags) ||
							    !prdev || test_bit(Faulty, &prdev->flags))
								continue;
						}
						if (test_bit(R5_UPTODATE, &sh->dev[j].flags) ||
						    test_bit(R5_Wantcompute, &sh->dev[j].flags))
							continue;
						/* readable from an in-sync member: not ours
						 * to decode (see above).  analyse_stripe drops
						 * R5_Insync for a recoverable read error and
						 * for a recorded bad block, so those slots
						 * still decode here. */
						if (!is_parity_disk(sh, j) &&
						    test_bit(R5_Insync, &sh->dev[j].flags))
							continue;
						/* A busy slot is not a
						 * reconstruction target:
						 * R5_SkipCopy means dev->page
						 * aliases an in-flight write's
						 * bio page (decoding into it
						 * clobbers the user's write
						 * payload — seen as fio verify
						 * EILSEQ under degraded churn),
						 * and R5_LOCKED means a
						 * read/write already owns the
						 * page.  Both are being
						 * refreshed by their own I/O;
						 * decode the rest without them. */
						if (test_bit(R5_SkipCopy, &sh->dev[j].flags) ||
						    test_bit(R5_LOCKED, &sh->dev[j].flags))
							continue;
						if (is_parity_disk(sh, j)) {
							pmask |= 1UL << j;
							continue;
						}
						set_bit(R5_Wantcompute, &sh->dev[j].flags);
						if (t < 0)
							t = j;
						else if (t2 < 0)
							t2 = j;
						cnt++;
					}
					/* ops_run_compute_km re-encodes a parity target from
					 * ALL k data slots, so it may only be a target once
					 * every data slot is cached or being decoded (a scrub
					 * has read them all; a plain read has not). */
					all_data = true;
					for (j = 0; all_data && j < disks; j++)
						if (!is_parity_disk(sh, j) &&
						    !test_bit(R5_UPTODATE, &sh->dev[j].flags) &&
						    !test_bit(R5_Wantcompute, &sh->dev[j].flags))
							all_data = false;
					for (j = disks; pmask && all_data && j--; ) {
						if (!(pmask & (1UL << j)))
							continue;
						set_bit(R5_Wantcompute, &sh->dev[j].flags);
						if (t < 0)
							t = j;
						else if (t2 < 0)
							t2 = j;
						cnt++;
					}
					if (cnt) {
						pr_debug("Computing(km) stripe %llu: %d missing data block(s)\n",
							 (unsigned long long)sh->sector, cnt);
						set_bit(STRIPE_COMPUTE_RUN, &sh->state);
						set_bit(STRIPE_OP_COMPUTE_BLK, &s->ops_request);
						sh->ops.target = t;
						sh->ops.target2 = t2;
						s->uptodate += cnt;
						s->req_compute = 1;
						return 1;
					}
				}
				/* not enough survivors yet, or only parity missing
				 * here — fall through to read this survivor */
			}
			if (test_bit(R5_Insync, &dev->flags)) {
				set_bit(R5_LOCKED, &dev->flags);
				set_bit(R5_Wantread, &dev->flags);
				s->locked++;
				pr_debug("Reading block %d (sync=%d)\n",
					 disk_idx, s->syncing);
			}
			return 0;
		}

		/*
		 * In the raid6 case if the only non-uptodate disk is P
		 * then we already trusted P to compute the other failed
		 * drives. It is safe to compute rather than re-read P.
		 * In other cases we only compute blocks from failed
		 * devices, otherwise check/repair might fail to detect
		 * a real inconsistency.
		 */

		if ((s->uptodate == disks - 1) &&
		    ((sh->qd_idx >= 0 && sh->pd_idx == disk_idx) ||
		    (s->failed && (disk_idx == s->failed_num[0] ||
				   disk_idx == s->failed_num[1])))) {
			/* have disk failed, and we're requested to fetch it;
			 * do compute it
			 */
			pr_debug("Computing stripe %llu block %d\n",
			       (unsigned long long)sh->sector, disk_idx);
			set_bit(STRIPE_COMPUTE_RUN, &sh->state);
			set_bit(STRIPE_OP_COMPUTE_BLK, &s->ops_request);
			set_bit(R5_Wantcompute, &dev->flags);
			sh->ops.target = disk_idx;
			sh->ops.target2 = -1; /* no 2nd target */
			s->req_compute = 1;
			/* Careful: from this point on 'uptodate' is in the eye
			 * of raid_run_ops which services 'compute' operations
			 * before writes. R5_Wantcompute flags a block that will
			 * be R5_UPTODATE by the time it is needed for a
			 * subsequent operation.
			 */
			s->uptodate++;
			return 1;
		} else if (s->uptodate == disks-2 && s->failed >= 2) {
			/* Computing 2-failure is *very* expensive; only
			 * do it if failed >= 2
			 */
			int other;
			for (other = disks; other--; ) {
				if (other == disk_idx)
					continue;
				if (!test_bit(R5_UPTODATE,
				      &sh->dev[other].flags))
					break;
			}
			BUG_ON(other < 0);
			/* Upstream 52e4324935be ("md/raid5: skip 2-failure compute
			 * when other disk is R5_LOCKED"): with skip_copy on a
			 * doubly-degraded array the other target may be R5_LOCKED
			 * (write in flight, page aliased to the bio) — reconstructing
			 * into it is unsafe and trips the R5_SkipCopy/R5_UPTODATE
			 * WARN in ops_run_io(). Defer the compute.  R5_SkipCopy
			 * alone (member write completed, clean_event still
			 * pending, so !LOCKED) aliases the page just the same —
			 * defer for it too. */
			if (test_bit(R5_LOCKED, &sh->dev[other].flags) ||
			    test_bit(R5_SkipCopy, &sh->dev[other].flags))
				return 0;
			pr_debug("Computing stripe %llu blocks %d,%d\n",
			       (unsigned long long)sh->sector,
			       disk_idx, other);
			set_bit(STRIPE_COMPUTE_RUN, &sh->state);
			set_bit(STRIPE_OP_COMPUTE_BLK, &s->ops_request);
			set_bit(R5_Wantcompute, &sh->dev[disk_idx].flags);
			set_bit(R5_Wantcompute, &sh->dev[other].flags);
			sh->ops.target = disk_idx;
			sh->ops.target2 = other;
			s->uptodate += 2;
			s->req_compute = 1;
			return 1;
		} else if (test_bit(R5_Insync, &dev->flags)) {
			set_bit(R5_LOCKED, &dev->flags);
			set_bit(R5_Wantread, &dev->flags);
			s->locked++;
			pr_debug("Reading block %d (sync=%d)\n",
				disk_idx, s->syncing);
		}
	}

	return 0;
}

/*
 * handle_stripe_fill - read or compute data to satisfy pending requests.
 */
static void handle_stripe_fill(struct stripe_head *sh,
			       struct stripe_head_state *s,
			       int disks)
{
	int i;

	/* look for blocks to read/compute, skip this if a compute
	 * is already in flight, or if the stripe contents are in the
	 * midst of changing due to a write
	 */
	if (!test_bit(STRIPE_COMPUTE_RUN, &sh->state) && !sh->check_state &&
	    !sh->reconstruct_state) {

		/*
		 * For degraded stripe with data in journal, do not handle
		 * read requests yet, instead, flush the stripe to raid
		 * disks first, this avoids handling complex rmw of write
		 * back cache (prexor with orig_page, and then xor with
		 * page) in the read path
		 */
		if (s->to_read && s->injournal && s->failed) {
			if (test_bit(STRIPE_R5C_CACHING, &sh->state))
				r5c_make_stripe_write_out(sh);
			goto out;
		}

		for (i = disks; i--; )
			if (fetch_block(sh, s, i, disks))
				break;
	}
out:
	set_bit(STRIPE_HANDLE, &sh->state);
}

static void break_stripe_batch_list(struct stripe_head *head_sh,
				    unsigned long handle_flags);
/* handle_stripe_clean_event
 * any written block on an uptodate or failed drive can be returned.
 * Note that if we 'wrote' to a failed drive, it will be UPTODATE, but
 * never LOCKED, so we don't need to test 'failed' directly.
 */
static void handle_stripe_clean_event(struct r5conf *conf,
	struct stripe_head *sh, int disks)
{
	int i;
	struct r5dev *dev;
	int discard_pending = 0;
	struct stripe_head *head_sh = sh;
	bool do_endio = false;

	for (i = disks; i--; )
		if (sh->dev[i].written) {
			dev = &sh->dev[i];
			if (!test_bit(R5_LOCKED, &dev->flags) &&
			    (test_bit(R5_UPTODATE, &dev->flags) ||
			     test_bit(R5_Discard, &dev->flags) ||
			     test_bit(R5_SkipCopy, &dev->flags))) {
				/* We can return any write requests */
				struct bio *wbi, *wbi2;
				pr_debug("Return write for disc %d\n", i);
				if (test_and_clear_bit(R5_Discard, &dev->flags))
					clear_bit(R5_UPTODATE, &dev->flags);
				if (test_and_clear_bit(R5_SkipCopy, &dev->flags)) {
					WARN_ON(test_bit(R5_UPTODATE, &dev->flags));
				}
				do_endio = true;

returnbi:
				/* lost list: a block written whole reads again */
				if (test_and_clear_bit(R5_LostClear, &dev->flags))
					raidkm_lost_clear(conf, sh->sector,
						RAID5_STRIPE_SECTORS(conf),
						raidkm_sh_pdisk(conf, sh, i));
				dev->page = dev->orig_page;
				wbi = dev->written;
				dev->written = NULL;
				while (wbi && wbi->bi_iter.bi_sector <
					dev->sector + RAID5_STRIPE_SECTORS(conf)) {
					wbi2 = r5_next_bio(conf, wbi, dev->sector);
					md_write_end(conf->mddev);
					bio_endio(wbi);
					wbi = wbi2;
				}
				raidkm_stripe_bitmap_end(conf, sh);
				if (head_sh->batch_head) {
					sh = list_first_entry(&sh->batch_list,
							      struct stripe_head,
							      batch_list);
					if (sh != head_sh) {
						dev = &sh->dev[i];
						goto returnbi;
					}
				}
				sh = head_sh;
				dev = &sh->dev[i];
			} else if (test_bit(R5_Discard, &dev->flags))
				discard_pending = 1;
		}

	log_stripe_write_finished(sh);

	/* a discard waits for an in-flight write (written) of this stripe
	 * before it attaches, with native CRCs (make_discard_request); it
	 * registered its range before it looked at written, so with none
	 * registered nobody waits here.  The barrier: written cleared above,
	 * then nr_disc */
	if (do_endio && conf->csum) {
		smp_mb();
		if (atomic_read(&conf->csum->nr_disc))
			for (i = disks; i--; )
				if (test_and_clear_bit(R5_Overlap,
						       &sh->dev[i].flags))
					wake_up_bit(&sh->dev[i].flags,
						    R5_Overlap);
	}

	if (!discard_pending &&
	    test_bit(R5_Discard, &sh->dev[sh->pd_idx].flags)) {
		int hash, p, j;

		clear_bit(R5_Discard, &sh->dev[sh->pd_idx].flags);
		clear_bit(R5_UPTODATE, &sh->dev[sh->pd_idx].flags);
		/* raidkm m > 2: also clear the intermediate parity slots,
		 * otherwise R5_Discard stays set and the next stripe_alloc
		 * misroutes.  Empty loop for stock raid5/6. */
		for_each_intermediate_parity(sh, p, j) {
			clear_bit(R5_Discard, &sh->dev[p].flags);
			clear_bit(R5_UPTODATE, &sh->dev[p].flags);
		}
		if (sh->qd_idx >= 0) {
			clear_bit(R5_Discard, &sh->dev[sh->qd_idx].flags);
			clear_bit(R5_UPTODATE, &sh->dev[sh->qd_idx].flags);
		}
		/*
		 * SCSI discard will change some bio fields and the stripe has
		 * no updated data, so remove it from hash list and the stripe
		 * will be reinitialized
		 */
unhash:
		hash = sh->hash_lock_index;
		spin_lock_irq(conf->hash_locks + hash);
		remove_hash(sh);
		spin_unlock_irq(conf->hash_locks + hash);
		if (head_sh->batch_head) {
			sh = list_first_entry(&sh->batch_list,
					      struct stripe_head, batch_list);
			if (sh != head_sh)
					goto unhash;
		}
		sh = head_sh;

		/* now that discard is done we can proceed with any sync.  Out
		 * of the hash first, then the flag under stripe_lock, then the
		 * wake-up: a write or read that bounced off the discard
		 * (stripe_bio_overlaps) set R5_Overlap before the flag went,
		 * and one that sees the flag gone sees the stripe gone too
		 * (raidkm_stripe_gone) and gets a new one */
		spin_lock_irq(&sh->stripe_lock);
		clear_bit(STRIPE_DISCARD, &sh->state);
		spin_unlock_irq(&sh->stripe_lock);
		for (p = disks; p--; )
			if (test_and_clear_bit(R5_Overlap, &sh->dev[p].flags))
				wake_up_bit(&sh->dev[p].flags, R5_Overlap);

		if (test_bit(STRIPE_SYNC_REQUESTED, &sh->state))
			set_bit(STRIPE_HANDLE, &sh->state);

	}

	if (test_and_clear_bit(STRIPE_FULL_WRITE, &sh->state))
		if (atomic_dec_and_test(&conf->pending_full_writes))
			md_wakeup_thread(conf->mddev->thread);

	if (head_sh->batch_head && do_endio)
		break_stripe_batch_list(head_sh, STRIPE_EXPAND_SYNC_FLAGS);
}

/*
 * For RMW in write back cache, we need extra page in prexor to store the
 * old data. This page is stored in dev->orig_page.
 *
 * This function checks whether we have data for prexor. The exact logic
 * is:
 *       R5_UPTODATE && (!R5_InJournal || R5_OrigPageUPTDODATE)
 */
static inline bool uptodate_for_rmw(struct r5dev *dev)
{
	return (test_bit(R5_UPTODATE, &dev->flags)) &&
		(!test_bit(R5_InJournal, &dev->flags) ||
		 test_bit(R5_OrigPageUPTDODATE, &dev->flags));
}

/*
 * Does this stripe carry a write whose submitter asked not to be plugged?
 * Only called once a pass has decided to delay the stripe.
 */
static bool raidkm_stripe_has_sync_write(struct stripe_head *sh, int disks)
{
	bool found = false;
	int i;

	spin_lock_irq(&sh->stripe_lock);
	for (i = 0; i < disks && !found; i++) {
		struct bio *bi;

		/* a bio spanning several devs sits on several chains with one
		 * bi_next: walk this dev's part only, as every other reader
		 * of towrite does */
		for (bi = sh->dev[i].towrite;
		     bi && bi->bi_iter.bi_sector <
			   sh->dev[i].sector + RAID5_STRIPE_SECTORS(sh->raid_conf);
		     bi = r5_next_bio(sh->raid_conf, bi, sh->dev[i].sector))
			if (bi->bi_opf & REQ_SYNC) {
				found = true;
				break;
			}
	}
	spin_unlock_irq(&sh->stripe_lock);
	return found;
}

static int handle_stripe_dirtying(struct r5conf *conf,
				  struct stripe_head *sh,
				  struct stripe_head_state *s,
				  int disks)
{
	int rmw = 0, rcw = 0, i;
	sector_t recovery_cp = conf->mddev->recovery_cp;

	/*
	 * Stash mode: one stashed write per stripe at a time.  md lets the
	 * next write start once the parity is written, while the data still
	 * is -- that next write would find this one's record still on the
	 * stripe, take it for its own and go out with none, and the record
	 * left newest would be wrong for the stripe (recovery would solve
	 * from it).  Its completion handles the stripe again.
	 */
	if (unlikely(conf->stash)) {
		if (sh->stash_st)
			return 0;
		/*
		 * Nor while an earlier write to the stripe, stashed or not, is
		 * still out (its bios not returned): md lets the next write
		 * start once the parity is written, and that write's record
		 * would then describe parity that includes a block not yet on
		 * disk -- with that block old after a crash and one parity
		 * torn, recovery solves a neighbour wrong from it.
		 */
		for (i = disks; i--; )
			if (sh->dev[i].written)
				return 0;
	}


	/* Check whether resync is now happening or should start.
	 * If yes, then the array is dirty (after unclean shutdown or
	 * initial creation), so parity in some stripes might be inconsistent.
	 * In this case, we need to always do reconstruct-write, to ensure
	 * that in case of drive failure or read-error correction, we
	 * generate correct data from the parity.
	 */
	if (conf->rmw_level == PARITY_DISABLE_RMW ||
	    (recovery_cp < MaxSector && sh->sector >= recovery_cp &&
	     s->failed == 0) ||
	    /* the row map does not trust this row's parity (U/N/S) */
	    raidkm_rowmap_force_rcw(conf, sh->sector)) {
		/* Calculate the real rcw later - for now make it
		 * look like rcw is cheaper
		 */
		rcw = 1; rmw = 2;
		pr_debug("force RCW rmw_level=%u, recovery_cp=%llu sh->sector=%llu\n",
			 conf->rmw_level, (unsigned long long)recovery_cp,
			 (unsigned long long)sh->sector);
	} else for (i = disks; i--; ) {
		/* would I have to read this buffer for read_modify_write */
		struct r5dev *dev = &sh->dev[i];
		if (((dev->towrite && !delay_towrite(conf, dev, s)) ||
		     is_parity_disk(sh, i) ||
		     test_bit(R5_InJournal, &dev->flags)) &&
		    !test_bit(R5_LOCKED, &dev->flags) &&
		    !(uptodate_for_rmw(dev) ||
		      test_bit(R5_Wantcompute, &dev->flags))) {
			if (test_bit(R5_Insync, &dev->flags))
				rmw++;
			else
				rmw += 2*disks;  /* cannot read it */
		}
		/* Would I have to read this buffer for reconstruct_write */
		if (!test_bit(R5_OVERWRITE, &dev->flags) &&
		    !is_parity_disk(sh, i) &&
		    !test_bit(R5_LOCKED, &dev->flags) &&
		    !(test_bit(R5_UPTODATE, &dev->flags) ||
		      test_bit(R5_Wantcompute, &dev->flags))) {
			if (test_bit(R5_Insync, &dev->flags))
				rcw++;
			else
				rcw += 2*disks;
		}
	}

	pr_debug("for sector %llu state 0x%lx, rmw=%d rcw=%d\n",
		 (unsigned long long)sh->sector, sh->state, rmw, rcw);
	set_bit(STRIPE_HANDLE, &sh->state);
	if ((rmw < rcw || (rmw == rcw && conf->rmw_level == PARITY_PREFER_RMW)) && rmw > 0) {
		/* prefer read-modify-write, but need to get some data */
		mddev_add_trace_msg(conf->mddev, "raid5 rmw %llu %d",
				sh->sector, rmw);

		for (i = disks; i--; ) {
			struct r5dev *dev = &sh->dev[i];
			if (test_bit(R5_InJournal, &dev->flags) &&
			    dev->page == dev->orig_page &&
			    !test_bit(R5_LOCKED, &sh->dev[sh->pd_idx].flags)) {
				/* alloc page for prexor */
				struct page *p = alloc_page(GFP_NOIO);

				if (p) {
					dev->orig_page = p;
					continue;
				}

				/*
				 * alloc_page() failed, try use
				 * disk_info->extra_page
				 */
				if (!test_and_set_bit(R5C_EXTRA_PAGE_IN_USE,
						      &conf->cache_state)) {
					r5c_use_extra_page(sh);
					break;
				}

				/* extra_page in use, add to delayed_list */
				set_bit(STRIPE_DELAYED, &sh->state);
				s->waiting_extra_page = 1;
				return -EAGAIN;
			}
		}

		for (i = disks; i--; ) {
			struct r5dev *dev = &sh->dev[i];
			if (((dev->towrite && !delay_towrite(conf, dev, s)) ||
			     is_parity_disk(sh, i) ||
			     test_bit(R5_InJournal, &dev->flags)) &&
			    !test_bit(R5_LOCKED, &dev->flags) &&
			    !(uptodate_for_rmw(dev) ||
			      test_bit(R5_Wantcompute, &dev->flags)) &&
			    test_bit(R5_Insync, &dev->flags)) {
				/* R5_SkipCopy: dev->page aliases an in-flight
				 * write's bio page -- reading disk into it
				 * would clobber the write source (see the
				 * guard in need_this_block()).  Stay DELAYED;
				 * the write's completion re-handles the stripe
				 * and clean_event un-aliases the page. */
				if (test_bit(STRIPE_PREREAD_ACTIVE,
					     &sh->state) &&
				    !test_bit(R5_SkipCopy, &dev->flags)) {
					pr_debug("Read_old block %d for r-m-w\n",
						 i);
					set_bit(R5_LOCKED, &dev->flags);
					set_bit(R5_Wantread, &dev->flags);
					s->locked++;
				} else
					set_bit(STRIPE_DELAYED, &sh->state);
			}
		}
	}
	if ((rcw < rmw || (rcw == rmw && conf->rmw_level != PARITY_PREFER_RMW)) && rcw > 0) {
		/* want reconstruct write, but need to get some data */
		int qread =0;
		rcw = 0;
		for (i = disks; i--; ) {
			struct r5dev *dev = &sh->dev[i];
			if (!test_bit(R5_OVERWRITE, &dev->flags) &&
			    !is_parity_disk(sh, i) &&
			    !test_bit(R5_LOCKED, &dev->flags) &&
			    !(test_bit(R5_UPTODATE, &dev->flags) ||
			      test_bit(R5_Wantcompute, &dev->flags))) {
				rcw++;
				/* R5_SkipCopy: never read into the aliased
				 * write page (see the r-m-w site above); rcw
				 * stays nonzero so reconstruction holds off. */
				if (test_bit(R5_Insync, &dev->flags) &&
				    test_bit(STRIPE_PREREAD_ACTIVE,
					     &sh->state) &&
				    !test_bit(R5_SkipCopy, &dev->flags)) {
					pr_debug("Read_old block "
						"%d for Reconstruct\n", i);
					set_bit(R5_LOCKED, &dev->flags);
					set_bit(R5_Wantread, &dev->flags);
					s->locked++;
					qread++;
				} else
					set_bit(STRIPE_DELAYED, &sh->state);
			}
		}
		if (rcw && !mddev_is_dm(conf->mddev))
			blk_add_trace_msg(conf->mddev->gendisk->queue,
				"raid5 rcw %llu %d %d %d",
				(unsigned long long)sh->sector, rcw, qread,
				test_bit(STRIPE_DELAYED, &sh->state));
	}

	if (rcw > disks && rmw > disks &&
	    !test_bit(STRIPE_PREREAD_ACTIVE, &sh->state))
		set_bit(STRIPE_DELAYED, &sh->state);

	/*
	 * This pass decided to delay: it has prereads to do and no preread
	 * token.  make_stripe_request() gives a stripe that token when a
	 * REQ_SYNC write is added, so that write skips the plugging delay --
	 * but it is one token per stripe, taken with test_and_set, and it is
	 * spent when the FIRST write is issued.  A second write that landed on
	 * the stripe in between took nothing, and would be parked here on
	 * delayed_list, which only drains once no preread is active anywhere:
	 * not while the load that caused this lasts.  So give a stripe that
	 * still carries a REQ_SYNC write the token it should have had, and let
	 * it be handled again rather than parked -- the next pass has the token
	 * and issues the reads.  Checked only on this path, so a workload
	 * without REQ_SYNC writes never pays for the scan.
	 */
	if (READ_ONCE(sync_write_nodelay) &&
	    test_bit(STRIPE_DELAYED, &sh->state) &&
	    !test_bit(STRIPE_PREREAD_ACTIVE, &sh->state) &&
	    raidkm_stripe_has_sync_write(sh, disks) &&
	    !test_and_set_bit(STRIPE_PREREAD_ACTIVE, &sh->state)) {
		atomic_inc(&conf->preread_active_stripes);
		atomic64_inc(&conf->sync_token_regrant);
		clear_bit(STRIPE_DELAYED, &sh->state);
		set_bit(STRIPE_HANDLE, &sh->state);
	}

	/* now if nothing is locked, and if we have enough data,
	 * we can start a write request
	 */
	/* since handle_stripe can be called at any time we need to handle the
	 * case where a compute block operation has been submitted and then a
	 * subsequent call wants to start a write request.  raid_run_ops only
	 * handles the case where compute block and reconstruct are requested
	 * simultaneously.  If this is not the case then new writes need to be
	 * held off until the compute completes.
	 */
	/*
	 * raidkm degraded write with >= 2 failures: a failed DATA slot that
	 * isn't being fully overwritten must be reconstructed (from the
	 * surviving slots) before the parity re-encode, because the encode
	 * needs its current value.  The synchronous ops_run_compute_km decode
	 * reads its sources from the UPTODATE surviving slots — but
	 * schedule_reconstruction clears R5_UPTODATE on every parity slot
	 * (including the surviving parity the decode relies on).  If we let the
	 * write start in the same pass the decode bails with nsrc < k and
	 * silently corrupts the stripe.  Hold the write off until every such
	 * failed data slot is UPTODATE (reconstructed).
	 *
	 * The gate matches need_this_block(): only there do we proactively
	 * schedule the survivor reads that feed the decode.  At 1 failure
	 * reconstruction rides the stock raid6 compute path (survivor reads are
	 * PREREAD-gated), and deferring here would wait on reads that never get
	 * scheduled — a deadlock.
	 */
	if (is_raidkm(conf) && s->failed >= 2) {
		int kk = disks - raidkm_sh_m(sh), di;

		for (di = 0; di < kk; di++) {
			struct r5dev *d = &sh->dev[raidkm_data_slot(sh, di)];
			bool ow = d->towrite &&
				  test_bit(R5_OVERWRITE, &d->flags);

			if (!test_bit(R5_Insync, &d->flags) &&
			    !test_bit(R5_UPTODATE, &d->flags) && !ow)
				return 0;
		}
	}

	/*
	 * raidkm: never latch a write in the same pass as a pending compute.
	 *
	 * The stock gate below deliberately lets a write start alongside a
	 * requested compute ("raid_run_ops only handles the case where compute
	 * block and reconstruct are requested simultaneously"), which is safe
	 * for raid5/6 because ops_run_compute5/6 bind their source PAGES when
	 * raid_run_ops builds the async chain, before biodrain can touch them.
	 * ops_run_compute_km() does not: it re-derives its k decode sources
	 * from the R5_UPTODATE FLAGS at run time.  schedule_reconstruction()
	 * clears R5_UPTODATE on every draining data slot and every parity slot,
	 * so a write latched in the same pass destroys the source set of the
	 * compute it was paired with.  compute_km then sees nsrc < k, takes its
	 * "a decode source vanished" abandon path (correctly refusing to fake
	 * the result), unwinds the write latches and re-handles -- and the next
	 * pass rebuilds exactly the same trap.  The stripe spins forever with
	 * no member write ever issued: a permanent degraded-I/O livelock,
	 * reproducible at ANY m (m=2 included) whenever a read of a failed slot
	 * overlaps a write to the same stripe, which is just "mixed read/write
	 * on a degraded array at queue depth > 1".
	 *
	 * Holding the write for one pass costs a re-handle; the compute lands,
	 * clears STRIPE_COMPUTE_RUN and marks its target UPTODATE, and the
	 * write latches normally on the next pass.  It cannot stall: the
	 * compute's sources are survivor reads, independent of this write.
	 * (The s->failed >= 2 defer above guards a different hazard -- a failed
	 * DATA slot whose old value the parity re-encode still needs.)
	 */
	if (is_raidkm(conf) &&
	    (s->req_compute || test_bit(STRIPE_COMPUTE_RUN, &sh->state)))
		return 0;

	if ((s->req_compute || !test_bit(STRIPE_COMPUTE_RUN, &sh->state)) &&
	    (s->locked == 0 && (rcw == 0 || rmw == 0) &&
	     !test_bit(STRIPE_BIT_DELAY, &sh->state)))
		schedule_reconstruction(sh, s, rcw == 0, 0);
	return 0;
}

static void handle_parity_checks5(struct r5conf *conf, struct stripe_head *sh,
				struct stripe_head_state *s, int disks)
{
	struct r5dev *dev = NULL;

	BUG_ON(sh->batch_head);
	set_bit(STRIPE_HANDLE, &sh->state);

	switch (sh->check_state) {
	case check_state_idle:
		/* start a new check operation if there are no failures */
		if (s->failed == 0) {
			BUG_ON(s->uptodate != disks);
			sh->check_state = check_state_run;
			set_bit(STRIPE_OP_CHECK, &s->ops_request);
			clear_bit(R5_UPTODATE, &sh->dev[sh->pd_idx].flags);
			s->uptodate--;
			break;
		}
		dev = &sh->dev[s->failed_num[0]];
		fallthrough;
	case check_state_compute_result:
		sh->check_state = check_state_idle;
		if (!dev)
			dev = &sh->dev[sh->pd_idx];

		/* check that a write has not made the stripe insync */
		if (test_bit(STRIPE_INSYNC, &sh->state))
			break;

		/* either failed parity check, or recovery is happening */
		BUG_ON(!test_bit(R5_UPTODATE, &dev->flags));
		BUG_ON(s->uptodate != disks);

		set_bit(R5_LOCKED, &dev->flags);
		s->locked++;
		set_bit(R5_Wantwrite, &dev->flags);

		clear_bit(STRIPE_DEGRADED, &sh->state);
		set_bit(STRIPE_INSYNC, &sh->state);
		break;
	case check_state_run:
		break; /* we will be called again upon completion */
	case check_state_check_result:
		sh->check_state = check_state_idle;

		/* if a failure occurred during the check operation, leave
		 * STRIPE_INSYNC not set and let the stripe be handled again
		 */
		if (s->failed)
			break;

		/* handle a successful check operation, if parity is correct
		 * we are done.  Otherwise update the mismatch count and repair
		 * parity if !MD_RECOVERY_CHECK
		 */
		if ((sh->ops.zero_sum_result & SUM_CHECK_P_RESULT) == 0)
			/* parity is correct (on disc,
			 * not in buffer any more)
			 */
			set_bit(STRIPE_INSYNC, &sh->state);
		else {
			atomic64_add(RAID5_STRIPE_SECTORS(conf), &conf->mddev->resync_mismatches);
			if (test_bit(MD_RECOVERY_CHECK, &conf->mddev->recovery)) {
				/* don't try to repair!! */
				set_bit(STRIPE_INSYNC, &sh->state);
				pr_warn_ratelimited("%s: mismatch sector in range "
						    "%llu-%llu\n", mdname(conf->mddev),
						    (unsigned long long) sh->sector,
						    (unsigned long long) sh->sector +
						    RAID5_STRIPE_SECTORS(conf));
			} else {
				sh->check_state = check_state_compute_run;
				set_bit(STRIPE_COMPUTE_RUN, &sh->state);
				set_bit(STRIPE_OP_COMPUTE_BLK, &s->ops_request);
				set_bit(R5_Wantcompute,
					&sh->dev[sh->pd_idx].flags);
				sh->ops.target = sh->pd_idx;
				sh->ops.target2 = -1;
				s->uptodate++;
			}
		}
		break;
	case check_state_compute_run:
		break;
	default:
		pr_err("%s: unknown check_state: %d sector: %llu\n",
		       __func__, sh->check_state,
		       (unsigned long long) sh->sector);
		BUG();
	}
}

/*
 * Is stripe slot i written by this rebuild?  The populate slot of a
 * declustered population, or a slot whose member is live but not yet in sync
 * (a recovering member).  The member holding slot i is slot-dependent under
 * declustering.
 */
static bool raidkm_rebuild_target(struct r5conf *conf, struct stripe_head *sh,
				  int i, int pop)
{
	struct md_rdev *rdev = conf->disks[raidkm_sh_pdisk(conf, sh, i)].rdev;

	return i == pop ||
	       (rdev && !test_bit(Faulty, &rdev->flags) &&
		!test_bit(In_sync, &rdev->flags));
}

static void handle_parity_checks6(struct r5conf *conf, struct stripe_head *sh,
				  struct stripe_head_state *s,
				  int disks)
{
	int pd_idx = sh->pd_idx;
	int qd_idx = sh->qd_idx;
	struct r5dev *dev;

	BUG_ON(sh->batch_head);
	set_bit(STRIPE_HANDLE, &sh->state);

	/*
	 * raidkm recovery / hot-replace (ALL m, including m == 2): reconstruct a
	 * rebuilding slot with the layout-aware EC path.  This MUST cover m == 2
	 * too — falling through to the stock raid6 recovery below mis-rebuilds the
	 * parity slots of a rotating-layout array (stock geometry != raidkm's
	 * rotation), silently corrupting parity on exactly the stripes where the
	 * rebuilt disk is a P/Q slot.  The m == 2 *scrub* still uses the stock
	 * path further down (it is correct there); only recovery is pulled up.
	 */
	if (is_raidkm(conf)) {
		bool recovering = false;
		int pop = conf->dcl ? raidkm_dcl_pop_slot(conf, sh) : -1;
		int ri;

		/*
		 * Recovery / hot-replace detection.  A slot is being *rebuilt*
		 * (not merely failed) when its member is present and not faulty
		 * but not yet in-sync — i.e. a spare md is syncing into the slot.
		 * That is distinct from a truly-failed slot (faulty/missing
		 * rdev) seen during a degraded scrub, which we must not try to
		 * write.
		 *
		 * Declustered population (Phase 3) is the third variant: slot
		 * `pop` maps to the armed missing disk X — reconstruct it like
		 * a recovering slot, and the ops_run_io WRITE-side redirect
		 * lands it on the row's spare column.
		 */
		for (ri = 0; ri < disks; ri++) {
			struct md_rdev *rdev =
				conf->disks[raidkm_sh_pdisk(conf, sh, ri)].rdev;

			if (rdev && !test_bit(Faulty, &rdev->flags) &&
			    !test_bit(In_sync, &rdev->flags)) {
				recovering = true;
				break;
			}
		}

		if (recovering || pop >= 0) {
			/*
			 * Rebuild: reconstruct every recovering slot from the
			 * surviving members and write it to the rebuilt disk.
			 * Data slots are decoded by the fill path
			 * (gf_invert_matrix) and are UPTODATE by now; parity
			 * slots are re-encoded here from the complete data.  The
			 * surviving (in-sync) slots are left untouched — they
			 * already hold correct data on disk.  ops_run_io writes
			 * the recovering members (and skips any still-faulty
			 * slot) once we mark them R5_Wantwrite.
			 */
			int kk = disks - raidkm_sh_m(sh), i, ndata = 0;
			size_t bytes = RAID5_STRIPE_SIZE(conf);
			unsigned char **data;

			/* too many members gone to reconstruct — give up on this
			 * stripe rather than spin (md will fail the recovery). */
			if (s->failed > raidkm_sh_m(sh)) {
				set_bit(STRIPE_INSYNC, &sh->state);
				return;
			}
			/* every data slot must be present to re-encode parity;
			 * wait for the fill path to finish decoding a recovering
			 * data slot if it hasn't yet.  Data lives at logical
			 * order; map index -> physical slot. */
			for (i = 0; i < kk; i++)
				if (test_bit(R5_UPTODATE,
					     &sh->dev[raidkm_data_slot(sh, i)].flags))
					ndata++;
			if (ndata < kk)
				return;

			/* kk data pointers, then kk + 2 work pointers for
			 * the m == 2 gen_syndrome path */
			data = kmalloc_array(2 * kk + 2, sizeof(*data), GFP_NOIO);
			if (!data) {
				set_bit(STRIPE_HANDLE, &sh->state);
				return;
			}
			for (i = 0; i < kk; i++) {
				int slot = raidkm_data_slot(sh, i);
				data[i] = page_address(sh->dev[slot].page) +
					  sh->dev[slot].offset;
			}
			/* m == 2 rebuilding both P and Q: one gen_syndrome */
			if (raidkm_sh_m(sh) == 2) {
				int ps = raidkm_parity_slot(sh, 0);
				int qs = raidkm_parity_slot(sh, 1);

				if (raidkm_rebuild_target(conf, sh, ps, pop) &&
				    raidkm_rebuild_target(conf, sh, qs, pop) &&
				    !test_bit(R5_UPTODATE, &sh->dev[ps].flags) &&
				    !test_bit(R5_UPTODATE, &sh->dev[qs].flags) &&
				    raidkm_encode_pq2(kk, data,
					page_address(sh->dev[ps].page) +
					sh->dev[ps].offset,
					page_address(sh->dev[qs].page) +
					sh->dev[qs].offset, bytes,
					(void **)(data + kk))) {
					set_bit(R5_UPTODATE, &sh->dev[ps].flags);
					set_bit(R5_UPTODATE, &sh->dev[qs].flags);
				}
			}

			for (i = 0; i < disks; i++) {
				if (!raidkm_rebuild_target(conf, sh, i, pop))
					continue;	/* not a rebuild target */

				if (is_parity_disk(sh, i) && !test_bit(R5_UPTODATE,
							 &sh->dev[i].flags)) {
					/* recovering parity: re-encode this slot's
					 * parity row (its index relative to pd_idx)
					 * from the data into the slot's page. */
					int pj = (i - sh->pd_idx + disks) % disks;
					size_t toff = (size_t)pj * kk * 32;

					/* P: plain XOR; Q at m == 2: gen_syndrome
					 * (scratch allocated: not under the percpu
					 * lock here) */
					raidkm_ec_row(raidkm_a_matrix(sh) +
						      (size_t)(kk + pj) * kk, kk, data,
						      page_address(sh->dev[i].page) +
						      sh->dev[i].offset, bytes,
						      raidkm_g_gfni(sh) + toff,
						      raidkm_g_base(sh) + toff, NULL,
						      raidkm_sh_m(sh) == 2 && pj == 1,
						      NULL, 0, (void **)(data + kk));
					set_bit(R5_UPTODATE, &sh->dev[i].flags);
				}
				if (!test_bit(R5_UPTODATE, &sh->dev[i].flags))
					continue;	/* data slot not decodable */
				set_bit(R5_LOCKED, &sh->dev[i].flags);
				set_bit(R5_Wantwrite, &sh->dev[i].flags);
				s->locked++;
			}
			kfree(data);
			clear_bit(STRIPE_DEGRADED, &sh->state);
			set_bit(STRIPE_INSYNC, &sh->state);
			return;
		}
	}

	if (is_raidkm(conf) && raidkm_sh_isal(conf, sh)) {
		/*
		 * raid_km redesign: m > 2 scrub (and m == 2 at k == 1, see
		 * raidkm_sh_isal).  The verify/repair compute is
		 * a synchronous ISA-L re-encode in ops_run_check_pq, which sets
		 * zero_sum_result to a per-parity mismatch bitmask (bit p ==
		 * parity slot k+p) and, when repairing, fixes the mismatched
		 * parity pages in place.
		 *
		 * Degraded scrub: the fill path (need_this_block reads every
		 * block during sync; fetch_block reconstructs missing DATA via
		 * the Phase 6 decode) has already made all k data slots UPTODATE
		 * by the time we get here (locked == 0, compute done).  So we can
		 * still verify — and repair — the surviving parity while
		 * degraded; ops_run_check_pq skips parity slots whose disk is
		 * failed (their page was never read), and the failed slots simply
		 * aren't written back.
		 */
		switch (sh->check_state) {
		case check_state_idle: {
			int kk = disks - raidkm_sh_m(sh), i, ndata = 0;

			/* too many disks gone to reconstruct the data — give up */
			if (s->failed > raidkm_sh_m(sh)) {
				set_bit(STRIPE_INSYNC, &sh->state);
				break;
			}
			/* re-encoding parity needs every data slot present; if the
			 * decode hasn't finished yet, wait for the fill path. */
			for (i = 0; i < kk; i++)
				if (test_bit(R5_UPTODATE,
					     &sh->dev[raidkm_data_slot(sh, i)].flags))
					ndata++;
			if (ndata < kk)
				break;
			sh->ops.zero_sum_result = 0;
			sh->check_state = check_state_run_pq;
			set_bit(STRIPE_OP_CHECK, &s->ops_request);
			break;
		}
		case check_state_run:
		case check_state_run_q:
		case check_state_run_pq:
			break;	/* wait for ops_run_check_pq to complete */
		case check_state_check_result:
			sh->check_state = check_state_idle;
			if (test_bit(STRIPE_INSYNC, &sh->state))
				break;
			if (sh->ops.zero_sum_result == 0) {
				set_bit(STRIPE_INSYNC, &sh->state);
				break;
			}
			atomic64_add(RAID5_STRIPE_SECTORS(conf),
				     &conf->mddev->resync_mismatches);
			if (test_bit(MD_RECOVERY_CHECK, &conf->mddev->recovery)) {
				/* check-only: count, don't repair */
				set_bit(STRIPE_INSYNC, &sh->state);
				pr_warn_ratelimited("%s: mismatch sector in range %llu-%llu\n",
					mdname(conf->mddev),
					(unsigned long long)sh->sector,
					(unsigned long long)sh->sector +
					RAID5_STRIPE_SECTORS(conf));
			} else {
				int p;

				/* ops_run_check_pq already corrected the mismatched
				 * parity pages; schedule their write-back.  Bit p of
				 * zero_sum_result is parity index p -> physical slot
				 * raidkm_parity_slot(). */
				for (p = 0; p < raidkm_sh_m(sh); p++) {
					struct r5dev *d =
						&sh->dev[raidkm_parity_slot(sh, p)];

					if (!(sh->ops.zero_sum_result & (1 << p)))
						continue;
					/* If this slot mismatched because its on-disk
					 * parity was unreadable (silent corruption ->
					 * integrity EIO), ops_run_check_pq reconstructed
					 * the correct parity into the page; clear the read
					 * error and mark it a rewrite so the heal write is
					 * issued and the error state doesn't linger. */
					if (test_and_clear_bit(R5_ReadError, &d->flags)) {
						set_bit(R5_ReWrite, &d->flags);
						/* corrupt parity located via integrity EIO
						 * and rebuilt from data -> a self-heal.
						 * (A plain parity mismatch has no R5_ReadError
						 * and is not counted here.) */
						atomic64_inc(&conf->healed_blocks);
					}
					set_bit(R5_UPTODATE, &d->flags);
					set_bit(R5_LOCKED, &d->flags);
					set_bit(R5_Wantwrite, &d->flags);
					s->locked++;
				}
				clear_bit(STRIPE_DEGRADED, &sh->state);
				set_bit(STRIPE_INSYNC, &sh->state);
			}
			break;
		default:
			set_bit(STRIPE_INSYNC, &sh->state);
			break;
		}
		return;
	}

	BUG_ON(s->failed > 2);

	/* Want to check and possibly repair P and Q.
	 * However there could be one 'failed' device, in which
	 * case we can only check one of them, possibly using the
	 * other to generate missing data
	 */

	switch (sh->check_state) {
	case check_state_idle:
		/* start a new check operation if there are < 2 failures */
		if (s->failed == s->q_failed) {
			/* The only possible failed device holds Q, so it
			 * makes sense to check P (If anything else were failed,
			 * we would have used P to recreate it).
			 */
			sh->check_state = check_state_run;
		}
		if (!s->q_failed && s->failed < 2) {
			/* Q is not failed, and we didn't use it to generate
			 * anything, so it makes sense to check it
			 */
			if (sh->check_state == check_state_run)
				sh->check_state = check_state_run_pq;
			else
				sh->check_state = check_state_run_q;
		}

		/* discard potentially stale zero_sum_result */
		sh->ops.zero_sum_result = 0;

		if (sh->check_state == check_state_run) {
			/* async_xor_zero_sum destroys the contents of P */
			clear_bit(R5_UPTODATE, &sh->dev[pd_idx].flags);
			s->uptodate--;
		}
		if (sh->check_state >= check_state_run &&
		    sh->check_state <= check_state_run_pq) {
			/* async_syndrome_zero_sum preserves P and Q, so
			 * no need to mark them !uptodate here
			 */
			set_bit(STRIPE_OP_CHECK, &s->ops_request);
			break;
		}

		/* we have 2-disk failure */
		BUG_ON(s->failed != 2);
		fallthrough;
	case check_state_compute_result:
		sh->check_state = check_state_idle;

		/* check that a write has not made the stripe insync */
		if (test_bit(STRIPE_INSYNC, &sh->state))
			break;

		/* now write out any block on a failed drive,
		 * or P or Q if they were recomputed
		 */
		dev = NULL;
		if (s->failed == 2) {
			dev = &sh->dev[s->failed_num[1]];
			s->locked++;
			set_bit(R5_LOCKED, &dev->flags);
			set_bit(R5_Wantwrite, &dev->flags);
		}
		if (s->failed >= 1) {
			dev = &sh->dev[s->failed_num[0]];
			s->locked++;
			set_bit(R5_LOCKED, &dev->flags);
			set_bit(R5_Wantwrite, &dev->flags);
		}
		if (sh->ops.zero_sum_result & SUM_CHECK_P_RESULT) {
			dev = &sh->dev[pd_idx];
			s->locked++;
			set_bit(R5_LOCKED, &dev->flags);
			set_bit(R5_Wantwrite, &dev->flags);
		}
		if (sh->ops.zero_sum_result & SUM_CHECK_Q_RESULT) {
			dev = &sh->dev[qd_idx];
			s->locked++;
			set_bit(R5_LOCKED, &dev->flags);
			set_bit(R5_Wantwrite, &dev->flags);
		}
		if (dev && !test_bit(R5_UPTODATE, &dev->flags)) {
			ptrdiff_t di = dev - (struct r5dev *)&sh->dev;
			struct md_rdev *drdev = conf->disks[
				raidkm_sh_pdisk(conf, sh, (int)di)].rdev;

			/*
			 * raidkm deliberately does NOT reconstruct a parity
			 * slot that lives on a dead member during a degraded
			 * scrub (fetch_block: the write-back can never land,
			 * and a computed-but-unwritable slot wedges the
			 * stripe).  Reaching here with such a slot is the
			 * expected shape of every degraded declustered scrub
			 * row whose failed member holds P or Q — drop the
			 * writeback quietly.  The same holds for a slot in a
			 * LIVE member's bad-block range: analyse_stripe leaves
			 * it !R5_Insync, fetch_block does not reconstruct that
			 * parity, and stock raid6 would skip the write to the
			 * acknowledged bad block anyway.  Any other
			 * not-uptodate dev (in-sync slot on a live member) is
			 * still a real bug: keep the WARN.
			 */
			WARN_ONCE(drdev && !test_bit(Faulty, &drdev->flags) &&
				  test_bit(R5_Insync, &dev->flags),
				  "%s: disk%td not up to date\n",
				  mdname(conf->mddev), di);
			clear_bit(R5_LOCKED, &dev->flags);
			clear_bit(R5_Wantwrite, &dev->flags);
			s->locked--;
		}
		clear_bit(STRIPE_DEGRADED, &sh->state);

		set_bit(STRIPE_INSYNC, &sh->state);
		break;
	case check_state_run:
	case check_state_run_q:
	case check_state_run_pq:
		break; /* we will be called again upon completion */
	case check_state_check_result:
		sh->check_state = check_state_idle;

		/* handle a successful check operation, if parity is correct
		 * we are done.  Otherwise update the mismatch count and repair
		 * parity if !MD_RECOVERY_CHECK
		 */
		if (sh->ops.zero_sum_result == 0) {
			/* both parities are correct */
			if (!s->failed)
				set_bit(STRIPE_INSYNC, &sh->state);
			else {
				/* in contrast to the raid5 case we can validate
				 * parity, but still have a failure to write
				 * back
				 */
				sh->check_state = check_state_compute_result;
				/* Returning at this point means that we may go
				 * off and bring p and/or q uptodate again so
				 * we make sure to check zero_sum_result again
				 * to verify if p or q need writeback
				 */
			}
		} else {
			atomic64_add(RAID5_STRIPE_SECTORS(conf), &conf->mddev->resync_mismatches);
			if (test_bit(MD_RECOVERY_CHECK, &conf->mddev->recovery)) {
				/* don't try to repair!! */
				set_bit(STRIPE_INSYNC, &sh->state);
				pr_warn_ratelimited("%s: mismatch sector in range "
						    "%llu-%llu\n", mdname(conf->mddev),
						    (unsigned long long) sh->sector,
						    (unsigned long long) sh->sector +
						    RAID5_STRIPE_SECTORS(conf));
			} else {
				int *target = &sh->ops.target;

				sh->ops.target = -1;
				sh->ops.target2 = -1;
				sh->check_state = check_state_compute_run;
				set_bit(STRIPE_COMPUTE_RUN, &sh->state);
				set_bit(STRIPE_OP_COMPUTE_BLK, &s->ops_request);
				if (sh->ops.zero_sum_result & SUM_CHECK_P_RESULT) {
					set_bit(R5_Wantcompute,
						&sh->dev[pd_idx].flags);
					*target = pd_idx;
					target = &sh->ops.target2;
					s->uptodate++;
				}
				if (sh->ops.zero_sum_result & SUM_CHECK_Q_RESULT) {
					set_bit(R5_Wantcompute,
						&sh->dev[qd_idx].flags);
					*target = qd_idx;
					s->uptodate++;
				}
			}
		}
		break;
	case check_state_compute_run:
		break;
	default:
		pr_warn("%s: unknown check_state: %d sector: %llu\n",
			__func__, sh->check_state,
			(unsigned long long) sh->sector);
		BUG();
	}
}

static void handle_stripe_expansion(struct r5conf *conf, struct stripe_head *sh)
{
	int i;

	/* We have read all the blocks in this stripe and now we need to
	 * copy some of them into a target stripe for expand.
	 */
	struct dma_async_tx_descriptor *tx = NULL;
	BUG_ON(sh->batch_head);
	clear_bit(STRIPE_EXPAND_SOURCE, &sh->state);
	for (i = 0; i < sh->disks; i++)
		if (!is_parity_disk(sh, i)) {
			int dd_idx, j;
			struct stripe_head *sh2;
			struct async_submit_ctl submit;

			sector_t bn = raid5_compute_blocknr(sh, i, 1);
			sector_t s = raid5_compute_sector(conf, bn, 0,
							  &dd_idx, NULL);
			sh2 = raid5_get_active_stripe(conf, NULL, s, 0,
				R5_GAS_NOBLOCK | R5_GAS_NOQUIESCE);
			if (sh2 == NULL)
				/* so far only the early blocks of this stripe
				 * have been requested.  When later blocks
				 * get requested, we will try again
				 */
				continue;
			if (!test_bit(STRIPE_EXPANDING, &sh2->state) ||
			   test_bit(R5_Expanded, &sh2->dev[dd_idx].flags)) {
				/* must have already done this block */
				raid5_release_stripe(sh2);
				continue;
			}

			/* place all the copies on one channel */
			init_async_submit(&submit, 0, tx, NULL, NULL, NULL);
			tx = async_memcpy(sh2->dev[dd_idx].page,
					  sh->dev[i].page, sh2->dev[dd_idx].offset,
					  sh->dev[i].offset, RAID5_STRIPE_SIZE(conf),
					  &submit);

			set_bit(R5_Expanded, &sh2->dev[dd_idx].flags);
			set_bit(R5_UPTODATE, &sh2->dev[dd_idx].flags);
			/* destination is ready once every DATA slot has been
			 * copied in; skip all parity slots (m for raidkm — the
			 * old pd_idx/qd_idx test missed the m>2 intermediates). */
			for (j = 0; j < conf->raid_disks; j++)
				if (!is_parity_disk(sh2, j) &&
				    !test_bit(R5_Expanded, &sh2->dev[j].flags))
					break;
			if (j == conf->raid_disks) {
				set_bit(STRIPE_EXPAND_READY, &sh2->state);
				set_bit(STRIPE_HANDLE, &sh2->state);
			}
			raid5_release_stripe(sh2);

		}
	/* done submitting copies, wait for them to complete */
	async_tx_quiesce(&tx);
}

/*
 * handle_stripe - do things to a stripe.
 *
 * We lock the stripe by setting STRIPE_ACTIVE and then examine the
 * state of various bits to see what needs to be done.
 * Possible results:
 *    return some read requests which now have data
 *    return some write requests which are safely on storage
 *    schedule a read on some buffers
 *    schedule a write of some buffers
 *    return confirmation of parity correctness
 *
 */

static void analyse_stripe(struct stripe_head *sh, struct stripe_head_state *s)
{
	struct r5conf *conf = sh->raid_conf;
	int disks = sh->disks;
	struct r5dev *dev;
	int i;
	int do_recovery = 0;

	memset(s, 0, sizeof(*s));

	s->expanding = test_bit(STRIPE_EXPAND_SOURCE, &sh->state) && !sh->batch_head;
	s->expanded = test_bit(STRIPE_EXPAND_READY, &sh->state) && !sh->batch_head;
	for (i = 0; i < RAIDKM_MAX_M; i++)
		s->failed_num[i] = -1;
	s->log_failed = r5l_log_disk_error(conf);

	/* Now to look around and see what can be done */
	for (i=disks; i--; ) {
		struct md_rdev *rdev;
		int is_bad = 0;

		dev = &sh->dev[i];

		pr_debug("check %d: state 0x%lx read %p write %p written %p\n",
			 i, dev->flags,
			 dev->toread, dev->towrite, dev->written);
		/* maybe we can reply to a read
		 *
		 * new wantfill requests are only permitted while
		 * ops_complete_biofill is guaranteed to be inactive
		 */
		if (test_bit(R5_UPTODATE, &dev->flags) && dev->toread &&
		    !test_bit(STRIPE_BIOFILL_RUN, &sh->state) &&
		    !test_bit(R5_CsumPending, &dev->flags))
			set_bit(R5_Wantfill, &dev->flags);

		/* native csum: a block read from disk but not yet verified holds
		 * the whole stripe -- handle_stripe queues the verify workqueue and
		 * returns until it clears, so we only ever act on verified blocks. */
		if (test_bit(R5_CsumPending, &dev->flags))
			s->csum_pending++;

		/* now count some things */
		if (test_bit(R5_LOCKED, &dev->flags))
			s->locked++;
		if (test_bit(R5_UPTODATE, &dev->flags))
			s->uptodate++;
		if (test_bit(R5_Wantcompute, &dev->flags)) {
			s->compute++;
			/* raidkm m > 2 can reconstruct up to m blocks at once;
			 * raid4/5/6 cap at max_degraded (1/1/2). */
			BUG_ON(s->compute > conf->max_degraded);
		}

		if (test_bit(R5_Wantfill, &dev->flags))
			s->to_fill++;
		else if (dev->toread)
			s->to_read++;
		if (dev->towrite) {
			s->to_write++;
			if (!test_bit(R5_OVERWRITE, &dev->flags))
				s->non_overwrite++;
		}
		if (dev->written)
			s->written++;
		/* Prefer to use the replacement for reads, but only
		 * if it is recovered enough and has no bad blocks.
		 */
		rdev = conf->disks[raidkm_sh_pdisk(conf, sh, i)].replacement;
		if (rdev && !test_bit(Faulty, &rdev->flags) &&
		    rdev->recovery_offset >= sh->sector + RAID5_STRIPE_SECTORS(conf) &&
		    !rk_has_badblock(rdev, sh->sector,
				     RAID5_STRIPE_SECTORS(conf)))
			set_bit(R5_ReadRepl, &dev->flags);
		else {
			if (rdev && !test_bit(Faulty, &rdev->flags))
				set_bit(R5_NeedReplace, &dev->flags);
			else
				clear_bit(R5_NeedReplace, &dev->flags);
			rdev = conf->disks[raidkm_sh_pdisk(conf, sh, i)].rdev;
			clear_bit(R5_ReadRepl, &dev->flags);
		}
		if (rdev && test_bit(Faulty, &rdev->flags))
			rdev = NULL;
		if (rdev) {
			is_bad = rk_has_badblock(rdev, sh->sector,
						 RAID5_STRIPE_SECTORS(conf));
			if (s->blocked_rdev == NULL
			    && (test_bit(Blocked, &rdev->flags)
				|| is_bad < 0)) {
				if (is_bad < 0)
					set_bit(BlockedBadBlocks,
						&rdev->flags);
				s->blocked_rdev = rdev;
				atomic_inc(&rdev->nr_pending);
			}
		}
		clear_bit(R5_Insync, &dev->flags);
		if (!rdev)
			/* Not in-sync */;
		else if (is_bad) {
			/* also not in-sync */
			if (!test_bit(WriteErrorSeen, &rdev->flags) &&
			    test_bit(R5_UPTODATE, &dev->flags)) {
				/* treat as in-sync, but with a read error
				 * which we can now try to correct
				 */
				set_bit(R5_Insync, &dev->flags);
				set_bit(R5_ReadError, &dev->flags);
			}
		} else if (test_bit(In_sync, &rdev->flags))
			set_bit(R5_Insync, &dev->flags);
		else if (sh->sector + RAID5_STRIPE_SECTORS(conf) <= rdev->recovery_offset)
			/* in sync if before recovery_offset */
			set_bit(R5_Insync, &dev->flags);
		else if (conf->rowmap &&
			 raidkm_rowmap_rec_skipped(conf, sh->sector))
			/* a row this recovery skipped as unused: in sync, so
			 * a write into it keeps the parity matching the
			 * member (raidkm_rowmap_rec_skipped()) */
			set_bit(R5_Insync, &dev->flags);
		else if (test_bit(R5_UPTODATE, &dev->flags) &&
			 test_bit(R5_Expanded, &dev->flags))
			/* If we've reshaped into here, we assume it is Insync.
			 * We will shortly update recovery_offset to make
			 * it official.
			 */
			set_bit(R5_Insync, &dev->flags);

		if (test_bit(R5_WriteError, &dev->flags)) {
			/* This flag does not apply to '.replacement'
			 * only to .rdev, so make sure to check that*/
			struct md_rdev *rdev2 =
				conf->disks[raidkm_sh_pdisk(conf, sh, i)].rdev;

			if (rdev2 == rdev)
				clear_bit(R5_Insync, &dev->flags);
			if (rdev2 && !test_bit(Faulty, &rdev2->flags)) {
				s->handle_bad_blocks = 1;
				atomic_inc(&rdev2->nr_pending);
			} else
				clear_bit(R5_WriteError, &dev->flags);
		}
		if (test_bit(R5_MadeGood, &dev->flags)) {
			/* This flag does not apply to '.replacement'
			 * only to .rdev, so make sure to check that*/
			struct md_rdev *rdev2 =
				conf->disks[raidkm_sh_pdisk(conf, sh, i)].rdev;

			if (rdev2 && !test_bit(Faulty, &rdev2->flags)) {
				s->handle_bad_blocks = 1;
				atomic_inc(&rdev2->nr_pending);
			} else
				clear_bit(R5_MadeGood, &dev->flags);
		}
		if (test_bit(R5_MadeGoodRepl, &dev->flags)) {
			struct md_rdev *rdev2 = conf->disks[
				raidkm_sh_pdisk(conf, sh, i)].replacement;

			if (rdev2 && !test_bit(Faulty, &rdev2->flags)) {
				s->handle_bad_blocks = 1;
				atomic_inc(&rdev2->nr_pending);
			} else
				clear_bit(R5_MadeGoodRepl, &dev->flags);
		}
		if (!test_bit(R5_Insync, &dev->flags)) {
			/* The ReadError flag will just be confusing now */
			clear_bit(R5_ReadError, &dev->flags);
			clear_bit(R5_ReWrite, &dev->flags);
		}
		if (test_bit(R5_ReadError, &dev->flags))
			clear_bit(R5_Insync, &dev->flags);
		if (!test_bit(R5_Insync, &dev->flags)) {
			if (s->failed < RAIDKM_MAX_M)
				s->failed_num[s->failed] = i;
			s->failed++;
			if (rdev && !test_bit(Faulty, &rdev->flags))
				do_recovery = 1;
			else if (!rdev) {
				rdev = conf->disks[
					raidkm_sh_pdisk(conf, sh, i)].replacement;
				if (rdev && !test_bit(Faulty, &rdev->flags))
					do_recovery = 1;
			}
		}

		if (test_bit(R5_InJournal, &dev->flags))
			s->injournal++;
		if (test_bit(R5_InJournal, &dev->flags) && dev->written)
			s->just_cached++;
	}
	if (test_bit(STRIPE_SYNCING, &sh->state)) {
		/* If there is a failed device being replaced,
		 *     we must be recovering.
		 * else if we are after recovery_cp, we must be syncing
		 * else if MD_RECOVERY_REQUESTED is set, we also are syncing.
		 * else we can only be replacing
		 * sync and recovery both need to read all devices, and so
		 * use the same flag.
		 */
		if (do_recovery ||
		    sh->sector >= conf->mddev->recovery_cp ||
		    test_bit(MD_RECOVERY_REQUESTED, &(conf->mddev->recovery)))
			s->syncing = 1;
		else
			s->replacing = 1;
	}
}

/*
 * Return '1' if this is a member of batch, or '0' if it is a lone stripe or
 * a head which can now be handled.
 */
static int clear_batch_ready(struct stripe_head *sh)
{
	struct stripe_head *tmp;
	if (!test_and_clear_bit(STRIPE_BATCH_READY, &sh->state))
		return (sh->batch_head && sh->batch_head != sh);
	spin_lock(&sh->stripe_lock);
	if (!sh->batch_head) {
		spin_unlock(&sh->stripe_lock);
		return 0;
	}

	/*
	 * this stripe could be added to a batch list before we check
	 * BATCH_READY, skips it
	 */
	if (sh->batch_head != sh) {
		spin_unlock(&sh->stripe_lock);
		return 1;
	}
	spin_lock(&sh->batch_lock);
	list_for_each_entry(tmp, &sh->batch_list, batch_list)
		clear_bit(STRIPE_BATCH_READY, &tmp->state);
	spin_unlock(&sh->batch_lock);
	spin_unlock(&sh->stripe_lock);

	/*
	 * BATCH_READY is cleared, no new stripes can be added.
	 * batch_list can be accessed without lock
	 */
	return 0;
}

static void break_stripe_batch_list(struct stripe_head *head_sh,
				    unsigned long handle_flags)
{
	struct stripe_head *sh, *next;
	int i;

	list_for_each_entry_safe(sh, next, &head_sh->batch_list, batch_list) {

		list_del_init(&sh->batch_list);

		WARN_ONCE(sh->state & ((1 << STRIPE_ACTIVE) |
					  (1 << STRIPE_SYNCING) |
					  (1 << STRIPE_REPLACED) |
					  (1 << STRIPE_DELAYED) |
					  (1 << STRIPE_BIT_DELAY) |
					  (1 << STRIPE_FULL_WRITE) |
					  (1 << STRIPE_BIOFILL_RUN) |
					  (1 << STRIPE_COMPUTE_RUN)  |
					  (1 << STRIPE_DISCARD) |
					  (1 << STRIPE_BATCH_READY) |
					  (1 << STRIPE_BATCH_ERR) |
					  (1 << STRIPE_BITMAP_PENDING)),
			"stripe state: %lx\n", sh->state);
		WARN_ONCE(head_sh->state & ((1 << STRIPE_DISCARD) |
					      (1 << STRIPE_REPLACED)),
			"head stripe state: %lx\n", head_sh->state);

		set_mask_bits(&sh->state, ~(STRIPE_EXPAND_SYNC_FLAGS |
					    (1 << STRIPE_PREREAD_ACTIVE) |
					    (1 << STRIPE_DEGRADED) |
					    (1 << STRIPE_ON_UNPLUG_LIST)),
			      head_sh->state & (1 << STRIPE_INSYNC));

		sh->check_state = head_sh->check_state;
		sh->reconstruct_state = head_sh->reconstruct_state;
		spin_lock_irq(&sh->stripe_lock);
		sh->batch_head = NULL;
		spin_unlock_irq(&sh->stripe_lock);
		for (i = 0; i < sh->disks; i++) {
			if (test_and_clear_bit(R5_Overlap, &sh->dev[i].flags))
				wake_up_bit(&sh->dev[i].flags, R5_Overlap);
			sh->dev[i].flags = head_sh->dev[i].flags &
				(~((1 << R5_WriteError) | (1 << R5_Overlap)));
		}
		if (handle_flags == 0 ||
		    sh->state & handle_flags)
			set_bit(STRIPE_HANDLE, &sh->state);
		raid5_release_stripe(sh);
	}
	spin_lock_irq(&head_sh->stripe_lock);
	head_sh->batch_head = NULL;
	spin_unlock_irq(&head_sh->stripe_lock);
	for (i = 0; i < head_sh->disks; i++)
		if (test_and_clear_bit(R5_Overlap, &head_sh->dev[i].flags))
			wake_up_bit(&head_sh->dev[i].flags, R5_Overlap);
	if (head_sh->state & handle_flags)
		set_bit(STRIPE_HANDLE, &head_sh->state);
}

/* A resync re-derives the native CRCs of the blocks it READS
 * (raidkm_csum_verify_stripe on a SYNCING stripe).  A block already up to
 * date in the stripe cache -- read before the resync reached it, verify
 * skipped in the resync window (udev's probe of block 0 at assembly) -- is
 * not read again, so its stale CRC would outlive the resync: a mismatch
 * (healed) at the first read after it, EIO if every copy is stale.  Before
 * a stripe starts syncing in that window, drop R5_UPTODATE from its clean
 * blocks so the sync reads them from disk.  Only on a quiet stripe (no
 * block I/O or queued verify, no compute, check, reconstruct or biofill
 * running): false
 * leaves STRIPE_SYNC_REQUESTED for the re-handle that the running work
 * ends with.  Called under sh->stripe_lock. */
static bool csum_test_no_reread;	/* testing only: the old behaviour */
module_param(csum_test_no_reread, bool, 0644);
MODULE_PARM_DESC(csum_test_no_reread,
		 "TESTING ONLY: a resync keeps blocks cached before it reached them (their native CRCs are not re-derived)");

static bool raidkm_csum_sync_reread(struct r5conf *conf, struct stripe_head *sh)
{
	int i;

	if (!conf->csum || !raidkm_csum_rederive(conf) || csum_test_no_reread)
		return true;
	if (sh->check_state || sh->reconstruct_state ||
	    test_bit(STRIPE_BIOFILL_RUN, &sh->state) ||
	    test_bit(STRIPE_COMPUTE_RUN, &sh->state))
		return false;
	/* R5_CsumPending: a read done whose verify is queued; the worker
	 * skips a block that is not up to date and leaves the gate for an
	 * endio that would never come -- wait for the verify instead */
	for (i = sh->disks; i--; )
		if (test_bit(R5_LOCKED, &sh->dev[i].flags) ||
		    test_bit(R5_CsumPending, &sh->dev[i].flags))
			return false;
	for (i = sh->disks; i--; ) {
		struct r5dev *dev = &sh->dev[i];

		if (test_bit(R5_UPTODATE, &dev->flags) &&
		    test_bit(R5_Insync, &dev->flags) &&
		    !dev->towrite && !dev->written &&
		    !test_bit(R5_Wantwrite, &dev->flags) &&
		    !test_bit(R5_InJournal, &dev->flags))
			clear_bit(R5_UPTODATE, &dev->flags);
	}
	return true;
}

static void handle_stripe(struct stripe_head *sh)
{
	struct stripe_head_state s;
	struct r5conf *conf = sh->raid_conf;
	int i;
	int prexor;
	int disks = sh->disks;
	struct r5dev *pdev, *qdev;

	clear_bit(STRIPE_HANDLE, &sh->state);

	/*
	 * handle_stripe should not continue handle the batched stripe, only
	 * the head of batch list or lone stripe can continue. Otherwise we
	 * could see break_stripe_batch_list warns about the STRIPE_ACTIVE
	 * is set for the batched stripe.
	 */
	if (clear_batch_ready(sh))
		return;

	if (test_and_set_bit_lock(STRIPE_ACTIVE, &sh->state)) {
		/* already being handled, ensure it gets handled
		 * again when current action finishes */
		set_bit(STRIPE_HANDLE, &sh->state);
		return;
	}

	if (test_and_clear_bit(STRIPE_BATCH_ERR, &sh->state))
		break_stripe_batch_list(sh, 0);

	if (test_bit(STRIPE_SYNC_REQUESTED, &sh->state) && !sh->batch_head) {
		spin_lock(&sh->stripe_lock);
		/*
		 * Cannot process 'sync' concurrently with 'discard'.
		 * Flush data in r5cache before 'sync'.
		 */
		if (!test_bit(STRIPE_R5C_PARTIAL_STRIPE, &sh->state) &&
		    !test_bit(STRIPE_R5C_FULL_STRIPE, &sh->state) &&
		    !test_bit(STRIPE_DISCARD, &sh->state) &&
		    raidkm_csum_sync_reread(conf, sh) &&
		    test_and_clear_bit(STRIPE_SYNC_REQUESTED, &sh->state)) {
			set_bit(STRIPE_SYNCING, &sh->state);
			clear_bit(STRIPE_INSYNC, &sh->state);
			clear_bit(STRIPE_REPLACED, &sh->state);
		}
		spin_unlock(&sh->stripe_lock);
	}
	clear_bit(STRIPE_DELAYED, &sh->state);

	pr_debug("handling stripe %llu, state=%#lx cnt=%d, "
		"pd_idx=%d, qd_idx=%d\n, check:%d, reconstruct:%d\n",
	       (unsigned long long)sh->sector, sh->state,
	       atomic_read(&sh->count), sh->pd_idx, sh->qd_idx,
	       sh->check_state, sh->reconstruct_state);

	analyse_stripe(sh, &s);

	if (test_bit(STRIPE_LOG_TRAPPED, &sh->state))
		goto finish;

	if (s.handle_bad_blocks ||
	    test_bit(MD_SB_CHANGE_PENDING, &conf->mddev->sb_flags)) {
		set_bit(STRIPE_HANDLE, &sh->state);
		goto finish;
	}

	if (unlikely(s.blocked_rdev)) {
		if (s.syncing || s.expanding || s.expanded ||
		    s.replacing || s.to_write || s.written) {
			set_bit(STRIPE_HANDLE, &sh->state);
			goto finish;
		}
		/* There is nothing for the blocked_rdev to block */
		rdev_dec_pending(s.blocked_rdev, conf->mddev);
		s.blocked_rdev = NULL;
	}

	/*
	 * Native checksum: if any block was read from disk but not yet verified,
	 * hold the WHOLE stripe.  Queue the csum workqueue (it takes a ref, fetches
	 * the tag -- which may block -- verifies, then re-handles the stripe) and
	 * return without processing.  We never return or reconstruct from an
	 * unverified block, matching load-all's "handle_stripe sees only verified
	 * blocks" guarantee.  STRIPE_HANDLE is intentionally NOT set here -- the
	 * worker sets it after verifying so the stripe re-enters handle_stripe.
	 */
	if (s.csum_pending) {
		raidkm_csum_queue_verify(conf, sh);
		goto finish;
	}

	if (s.to_fill && !test_bit(STRIPE_BIOFILL_RUN, &sh->state)) {
		set_bit(STRIPE_OP_BIOFILL, &s.ops_request);
		set_bit(STRIPE_BIOFILL_RUN, &sh->state);
	}

	pr_debug("locked=%d uptodate=%d to_read=%d"
	       " to_write=%d failed=%d failed_num=%d,%d\n",
	       s.locked, s.uptodate, s.to_read, s.to_write, s.failed,
	       s.failed_num[0], s.failed_num[1]);
	/*
	 * check if the array has lost more than max_degraded devices and,
	 * if so, some requests might need to be failed.
	 *
	 * When journal device failed (log_failed), we will only process
	 * the stripe if there is data need write to raid disks
	 */
	if (s.failed > raidkm_sh_m(sh) ||
	    (s.log_failed && s.injournal == 0)) {
		sh->check_state = 0;
		sh->reconstruct_state = 0;
		break_stripe_batch_list(sh, 0);
		if (s.to_read+s.to_write+s.written)
			handle_failed_stripe(conf, sh, &s, disks);
		if (s.syncing + s.replacing)
			handle_failed_sync(conf, sh, &s);
	}

	/* Now we check to see if any write operations have recently
	 * completed
	 */
	prexor = 0;
	if (sh->reconstruct_state == reconstruct_state_prexor_drain_result)
		prexor = 1;
	if (sh->reconstruct_state == reconstruct_state_drain_result ||
	    sh->reconstruct_state == reconstruct_state_prexor_drain_result) {
		sh->reconstruct_state = reconstruct_state_idle;

		/* All the 'written' buffers and the parity block are ready to
		 * be written back to disk
		 */
		if (is_raidkm(conf)) {
			int p;

			/* ops_complete_reconstruct sets R5_UPTODATE (or
			 * R5_Discard) on every parity slot, so assert all m,
			 * not just P+Q. */
			for (p = 0; p < raidkm_sh_m(sh); p++) {
				int pi = raidkm_parity_slot(sh, p);

				BUG_ON(!test_bit(R5_UPTODATE, &sh->dev[pi].flags) &&
				       !test_bit(R5_Discard, &sh->dev[pi].flags));
			}
		} else {
			BUG_ON(!test_bit(R5_UPTODATE, &sh->dev[sh->pd_idx].flags) &&
			       !test_bit(R5_Discard, &sh->dev[sh->pd_idx].flags));
			BUG_ON(sh->qd_idx >= 0 &&
			       !test_bit(R5_UPTODATE, &sh->dev[sh->qd_idx].flags) &&
			       !test_bit(R5_Discard, &sh->dev[sh->qd_idx].flags));
		}
		for (i = disks; i--; ) {
			struct r5dev *dev = &sh->dev[i];
			if (test_bit(R5_LOCKED, &dev->flags) &&
				(is_parity_disk(sh, i) ||
				 dev->written || test_bit(R5_InJournal,
							  &dev->flags))) {
				pr_debug("Writing block %d\n", i);
				set_bit(R5_Wantwrite, &dev->flags);
				if (prexor)
					continue;
				if (s.failed > 1)
					continue;
				if (!test_bit(R5_Insync, &dev->flags) ||
				    (is_parity_disk(sh, i) &&
				     s.failed == 0))
					set_bit(STRIPE_INSYNC, &sh->state);
			}
		}
		if (test_and_clear_bit(STRIPE_PREREAD_ACTIVE, &sh->state))
			s.dec_preread_active = 1;
	}

	/*
	 * might be able to return some write requests if the parity blocks
	 * are safe, or on a failed drive
	 */
	pdev = &sh->dev[sh->pd_idx];
	qdev = &sh->dev[sh->qd_idx];
	if (is_raidkm(conf)) {
		/*
		 * raidkm can fail > 2 slots; the raid6 failed_num[0..1] idiom
		 * misses pd/qd when they are the 3rd+ failure (analyse_stripe
		 * records failures high-slot-first, and pd_idx is the lowest
		 * parity slot — so when all parity fails pd lands at
		 * failed_num[2] and is wrongly seen as still-writable, wedging
		 * the clean_event gate below).  A slot is failed iff it is not
		 * Insync.  raidkm always has a qd_idx, so no effective_level
		 * shortcut for q.
		 */
		s.p_failed = !test_bit(R5_Insync, &pdev->flags);
		s.q_failed = !test_bit(R5_Insync, &qdev->flags);
	} else {
		s.p_failed = (s.failed >= 1 && s.failed_num[0] == sh->pd_idx)
			|| (s.failed >= 2 && s.failed_num[1] == sh->pd_idx);
		s.q_failed = (s.failed >= 1 && s.failed_num[0] == sh->qd_idx)
			|| (s.failed >= 2 && s.failed_num[1] == sh->qd_idx)
			|| conf->effective_level < 6;
	}

	if (s.written &&
	    intermediate_parity_writes_done(sh, &s) &&
	    (s.p_failed || ((test_bit(R5_Insync, &pdev->flags)
			     && !test_bit(R5_LOCKED, &pdev->flags)
			     && (test_bit(R5_UPTODATE, &pdev->flags) ||
				 test_bit(R5_Discard, &pdev->flags))))) &&
	    (s.q_failed || ((test_bit(R5_Insync, &qdev->flags)
			     && !test_bit(R5_LOCKED, &qdev->flags)
			     && (test_bit(R5_UPTODATE, &qdev->flags) ||
				 test_bit(R5_Discard, &qdev->flags))))))
		handle_stripe_clean_event(conf, sh, disks);

	if (s.just_cached)
		r5c_handle_cached_data_endio(conf, sh, disks);
	log_stripe_write_finished(sh);

	/* Now we might consider reading some blocks, either to check/generate
	 * parity, or to satisfy requests
	 * or to load a block that is being partially written.
	 */
	if (s.to_read || s.non_overwrite
	    || (s.to_write && s.failed)
	    || (s.syncing && (s.uptodate + s.compute < disks))
	    || s.replacing
	    || s.expanding)
		handle_stripe_fill(sh, &s, disks);

	/*
	 * When the stripe finishes full journal write cycle (write to journal
	 * and raid disk), this is the clean up procedure so it is ready for
	 * next operation.
	 */
	r5c_finish_stripe_write_out(conf, sh, &s);

	/*
	 * Now to consider new write requests, cache write back and what else,
	 * if anything should be read.  We do not handle new writes when:
	 * 1/ A 'write' operation (copy+xor) is already in flight.
	 * 2/ A 'check' operation is in flight, as it may clobber the parity
	 *    block.
	 * 3/ A r5c cache log write is in flight.
	 */

	if (!sh->reconstruct_state && !sh->check_state && !sh->log_io) {
		if (!r5c_is_writeback(conf->log)) {
			if (s.to_write)
				handle_stripe_dirtying(conf, sh, &s, disks);
		} else { /* write back cache */
			int ret = 0;

			/* First, try handle writes in caching phase */
			if (s.to_write)
				ret = r5c_try_caching_write(conf, sh, &s,
							    disks);
			/*
			 * If caching phase failed: ret == -EAGAIN
			 *    OR
			 * stripe under reclaim: !caching && injournal
			 *
			 * fall back to handle_stripe_dirtying()
			 */
			if (ret == -EAGAIN ||
			    /* stripe under reclaim: !caching && injournal */
			    (!test_bit(STRIPE_R5C_CACHING, &sh->state) &&
			     s.injournal > 0)) {
				ret = handle_stripe_dirtying(conf, sh, &s,
							     disks);
				if (ret == -EAGAIN)
					goto finish;
			}
		}
	}

	/* maybe we need to check and possibly fix the parity for this stripe
	 * Any reads will already have been scheduled, so we just see if enough
	 * data is available.  The parity check is held off while parity
	 * dependent operations are in flight.
	 */
	if (sh->check_state ||
	    (s.syncing && s.locked == 0 &&
	     !test_bit(STRIPE_COMPUTE_RUN, &sh->state) &&
	     !test_bit(STRIPE_INSYNC, &sh->state))) {
		if (conf->effective_level == 6)
			handle_parity_checks6(conf, sh, &s, disks);
		else
			handle_parity_checks5(conf, sh, &s, disks);
	}

	if ((s.replacing || s.syncing) && s.locked == 0
	    && !test_bit(STRIPE_COMPUTE_RUN, &sh->state)
	    && !test_bit(STRIPE_REPLACED, &sh->state)) {
		/* Write out to replacement devices where possible */
		for (i = 0; i < conf->raid_disks; i++)
			if (test_bit(R5_NeedReplace, &sh->dev[i].flags)) {
				WARN_ON(!test_bit(R5_UPTODATE, &sh->dev[i].flags));
				set_bit(R5_WantReplace, &sh->dev[i].flags);
				set_bit(R5_LOCKED, &sh->dev[i].flags);
				s.locked++;
			}
		if (s.replacing)
			set_bit(STRIPE_INSYNC, &sh->state);
		set_bit(STRIPE_REPLACED, &sh->state);
	}
	if ((s.syncing || s.replacing) && s.locked == 0 &&
	    !test_bit(STRIPE_COMPUTE_RUN, &sh->state) &&
	    test_bit(STRIPE_INSYNC, &sh->state)) {
		raidkm_done_sync(conf->mddev, RAID5_STRIPE_SECTORS(conf), 1);
		clear_bit(STRIPE_SYNCING, &sh->state);
		/* Declustered population: this address's spare write is on
		 * disk (locked drained through the write endio) — advance
		 * the prefix read-mark.  REQUESTED gates out plain resync
		 * stripes of the same group, which complete WITHOUT a
		 * population write and must never move the mark. */
		if (conf->dcl && conf->reb_pop >= 0 &&
		    test_bit(MD_RECOVERY_REQUESTED, &conf->mddev->recovery) &&
		    raidkm_dcl_pop_slot(conf, sh) >= 0)
			raidkm_dcl_pop_done(conf, sh->sector);
		if (test_and_clear_bit(R5_Overlap, &sh->dev[sh->pd_idx].flags))
			wake_up_bit(&sh->dev[sh->pd_idx].flags, R5_Overlap);
	}

	/* If the failed drives are just a ReadError, then we might need
	 * to progress the repair/check process
	 */
	if (s.failed <= raidkm_sh_m(sh) && !conf->mddev->ro)
		for (i = 0; i < s.failed; i++) {
			struct r5dev *dev = &sh->dev[s.failed_num[i]];
			if (test_bit(R5_ReadError, &dev->flags)
			    && !test_bit(R5_LOCKED, &dev->flags)
			    && test_bit(R5_UPTODATE, &dev->flags)
				) {
				if (!test_bit(R5_ReWrite, &dev->flags)) {
					set_bit(R5_Wantwrite, &dev->flags);
					set_bit(R5_ReWrite, &dev->flags);
					/* located a bad block and are rewriting the
					 * reconstructed data back -> a self-heal. */
					clear_bit(R5_IntegrityHeal, &dev->flags);
					atomic64_inc(&conf->healed_blocks);
				} else
					/* let's read it back */
					set_bit(R5_Wantread, &dev->flags);
				set_bit(R5_LOCKED, &dev->flags);
				s.locked++;
			}
		}

	/*
	 * raidkm durable integrity-heal.  A silently-corrupt DATA block
	 * (integrity BLK_STS_PROTECTION read error, flagged R5_IntegrityHeal)
	 * is reconstructed by fetch_block and normally rewritten by the
	 * R5_ReadError loop above.  But an m>2 parity repair (ops_run_check_pq)
	 * can hold the stripe across passes during which the read-error
	 * lifecycle clears R5_ReadError once the block is UPTODATE -- dropping
	 * it from s.failed so the loop above never rewrites it, and the on-disk
	 * corruption survives until a later scrub.  R5_IntegrityHeal persists
	 * the heal intent so the reconstructed block is rewritten in THIS pass,
	 * healing mixed data+parity corruption in one pass.  The loop above
	 * clears R5_IntegrityHeal when it heals, so a block whose R5_ReadError
	 * was retained (the common case) is not healed/counted twice.
	 */
	if (!conf->mddev->ro)
		for (i = 0; i < disks; i++) {
			struct r5dev *dev = &sh->dev[i];

			if (test_bit(R5_IntegrityHeal, &dev->flags)
			    && test_bit(R5_UPTODATE, &dev->flags)
			    && !test_bit(R5_LOCKED, &dev->flags)
			    && !test_bit(R5_ReWrite, &dev->flags)) {
				/* Schedule the heal write via R5_Wantwrite alone
				 * (ops_run_io issues on that).  Deliberately do NOT
				 * set R5_ReWrite: unlike the R5_ReadError loop these
				 * blocks are not a read error being corrected, and
				 * R5_ReWrite would linger (nothing clears it on this
				 * path once R5_ReadError is gone) and could later bias
				 * raid5_end_read_request toward failing the disk.
				 * Clearing R5_IntegrityHeal already prevents re-firing;
				 * the reconstructed data is written back -> a self-heal. */
				set_bit(R5_Wantwrite, &dev->flags);
				clear_bit(R5_IntegrityHeal, &dev->flags);
				atomic64_inc(&conf->healed_blocks);
				set_bit(R5_LOCKED, &dev->flags);
				s.locked++;
			}
		}

	/* Finish reconstruct operations initiated by the expansion process */
	if (sh->reconstruct_state == reconstruct_state_result) {
		struct stripe_head *sh_src
			= raid5_get_active_stripe(conf, NULL, sh->sector,
					sh->dcl_group,
					R5_GAS_PREVIOUS | R5_GAS_NOBLOCK |
					R5_GAS_NOQUIESCE);
		if (sh_src && test_bit(STRIPE_EXPAND_SOURCE, &sh_src->state)) {
			/* sh cannot be written until sh_src has been read.
			 * so arrange for sh to be delayed a little
			 */
			set_bit(STRIPE_DELAYED, &sh->state);
			set_bit(STRIPE_HANDLE, &sh->state);
			if (!test_and_set_bit(STRIPE_PREREAD_ACTIVE,
					      &sh_src->state))
				atomic_inc(&conf->preread_active_stripes);
			raid5_release_stripe(sh_src);
			goto finish;
		}
		if (sh_src)
			raid5_release_stripe(sh_src);

		sh->reconstruct_state = reconstruct_state_idle;
		clear_bit(STRIPE_EXPANDING, &sh->state);
		for (i = conf->raid_disks; i--; ) {
			set_bit(R5_Wantwrite, &sh->dev[i].flags);
			set_bit(R5_LOCKED, &sh->dev[i].flags);
			s.locked++;
		}
	}

	if (s.expanded && test_bit(STRIPE_EXPANDING, &sh->state) &&
	    !sh->reconstruct_state) {
		/* Need to write out all blocks after computing parity */
		sh->disks = conf->raid_disks;
		stripe_set_idx(sh->sector, conf, 0, sh);
		schedule_reconstruction(sh, &s, 1, 1);
	} else if (s.expanded && !sh->reconstruct_state && s.locked == 0) {
		clear_bit(STRIPE_EXPAND_READY, &sh->state);
		atomic_dec(&conf->reshape_stripes);
		wake_up(&conf->wait_for_reshape);
		raidkm_done_sync(conf->mddev, RAID5_STRIPE_SECTORS(conf), 1);
	}

	if (s.expanding && s.locked == 0 &&
	    !test_bit(STRIPE_COMPUTE_RUN, &sh->state))
		handle_stripe_expansion(conf, sh);

finish:
	/* wait for this device to become unblocked */
	if (unlikely(s.blocked_rdev)) {
		if (conf->mddev->external)
			md_wait_for_blocked_rdev(s.blocked_rdev,
						 conf->mddev);
		else
			/* Internal metadata will immediately
			 * be written by raid5d, so we don't
			 * need to wait here.
			 */
			rdev_dec_pending(s.blocked_rdev,
					 conf->mddev);
	}

	if (s.handle_bad_blocks)
		for (i = disks; i--; ) {
			struct md_rdev *rdev;
			struct r5dev *dev = &sh->dev[i];
			int pd = raidkm_sh_pdisk(conf, sh, i);

			if (test_and_clear_bit(R5_WriteError, &dev->flags)) {
				/* We own a safe reference to the rdev */
				rdev = conf->disks[pd].rdev;
				if (!rk_set_badblocks(rdev, sh->sector,
							RAID5_STRIPE_SECTORS(conf), 0))
					md_error(conf->mddev, rdev);
				rdev_dec_pending(rdev, conf->mddev);
			}
			if (test_and_clear_bit(R5_MadeGood, &dev->flags)) {
				rdev = conf->disks[pd].rdev;
				rdev_clear_badblocks(rdev, sh->sector,
						     RAID5_STRIPE_SECTORS(conf), 0);
				rdev_dec_pending(rdev, conf->mddev);
			}
			if (test_and_clear_bit(R5_MadeGoodRepl, &dev->flags)) {
				rdev = conf->disks[pd].replacement;
				if (!rdev)
					/* rdev have been moved down */
					rdev = conf->disks[pd].rdev;
				rdev_clear_badblocks(rdev, sh->sector,
						     RAID5_STRIPE_SECTORS(conf), 0);
				rdev_dec_pending(rdev, conf->mddev);
			}
		}

	if (s.ops_request)
		raid_run_ops(sh, s.ops_request);

	ops_run_io(sh, &s);

	if (s.dec_preread_active) {
		/* We delay this until after ops_run_io so that if make_request
		 * is waiting on a flush, it won't continue until the writes
		 * have actually been submitted.
		 */
		atomic_dec(&conf->preread_active_stripes);
		if (atomic_read(&conf->preread_active_stripes) <
		    IO_THRESHOLD)
			md_wakeup_thread(conf->mddev->thread);
	}

	clear_bit_unlock(STRIPE_ACTIVE, &sh->state);
}

static void raid5_activate_delayed(struct r5conf *conf)
	__must_hold(&conf->device_lock)
{
	bool drain = atomic_read(&conf->preread_active_stripes) < IO_THRESHOLD;
	unsigned int max_age = READ_ONCE(delayed_max_age_ms);

	/*
	 * The list drains when no preread is active anywhere -- which a
	 * saturating load of REQ_SYNC writes can prevent for as long as it
	 * lasts, and then whatever is parked here starves (measured on a
	 * rebuilding 8+2 under 4 KiB O_DIRECT random writes: submitters blocked
	 * behind a parked write for minutes, released the moment the load
	 * stopped).  So an entry is also activated once it has waited
	 * delayed_max_age_ms: long enough to keep the plugging the delay
	 * exists for, short enough that nothing waits on the load to end.  The
	 * list is FIFO, so the scan stops at the first young entry.  A backstop,
	 * not a deadline -- this runs from raid5d, so an array that goes idle
	 * with something parked waits for whatever next wakes it; the guard that
	 * keeps a sync write off the list in the first place is the fix.
	 */
	while (!list_empty(&conf->delayed_list)) {
		struct list_head *l = conf->delayed_list.next;
		struct stripe_head *sh = list_entry(l, struct stripe_head, lru);

		if (!drain) {
			if (!max_age ||
			    time_before(jiffies, sh->delayed_since +
						 msecs_to_jiffies(max_age)))
				break;
			atomic64_inc(&conf->delayed_aged);
		}
		list_del_init(l);
		clear_bit(STRIPE_DELAYED, &sh->state);
		if (!test_and_set_bit(STRIPE_PREREAD_ACTIVE, &sh->state))
			atomic_inc(&conf->preread_active_stripes);
		list_add_tail(&sh->lru, &conf->hold_list);
		raid5_wakeup_stripe_thread(sh);
	}
}

static void activate_bit_delay(struct r5conf *conf,
		struct list_head *temp_inactive_list)
	__must_hold(&conf->device_lock)
{
	struct list_head head;
	list_add(&head, &conf->bitmap_list);
	list_del_init(&conf->bitmap_list);
	while (!list_empty(&head)) {
		struct stripe_head *sh = list_entry(head.next, struct stripe_head, lru);
		int hash;
		list_del_init(&sh->lru);
		atomic_inc(&sh->count);
		hash = sh->hash_lock_index;
		__release_stripe(conf, sh, &temp_inactive_list[hash]);
	}
}

static int in_chunk_boundary(struct mddev *mddev, struct bio *bio)
{
	struct r5conf *conf = mddev->private;
	sector_t sector = bio->bi_iter.bi_sector;
	unsigned int chunk_sectors;
	unsigned int bio_sectors = bio_sectors(bio);

	chunk_sectors = min(conf->chunk_sectors, conf->prev_chunk_sectors);
	return  chunk_sectors >=
		((sector & (chunk_sectors - 1)) + bio_sectors);
}

/*
 *  add bio to the retry LIFO  ( in O(1) ... we are in interrupt )
 *  later sampled by raid5d.
 */
static void add_bio_to_retry(struct bio *bi,struct r5conf *conf)
{
	unsigned long flags;

	spin_lock_irqsave(&conf->device_lock, flags);

	bi->bi_next = conf->retry_read_aligned_list;
	conf->retry_read_aligned_list = bi;

	spin_unlock_irqrestore(&conf->device_lock, flags);
	md_wakeup_thread(conf->mddev->thread);
}

static struct bio *remove_bio_from_retry(struct r5conf *conf,
					 unsigned int *offset)
{
	struct bio *bi;

	bi = conf->retry_read_aligned;
	if (bi) {
		*offset = conf->retry_read_offset;
		conf->retry_read_aligned = NULL;
		return bi;
	}
	bi = conf->retry_read_aligned_list;
	if(bi) {
		conf->retry_read_aligned_list = bi->bi_next;
		bi->bi_next = NULL;
		*offset = 0;
	}

	return bi;
}

/* Native csum on the chunk-aligned read bypass: only whole, 4K-aligned blocks
 * can be checked against the per-block CRCs; anything else keeps the old
 * behaviour (stripe-cache path). */
static bool raidkm_csum_bio_verifiable(struct r5conf *conf, struct bio *bio)
{
	return !(bio->bi_iter.bi_sector & (RAID5_STRIPE_SECTORS(conf) - 1)) &&
	       !(bio->bi_iter.bi_size & (RAID5_STRIPE_SIZE(conf) - 1));
}

/* Verify a completed chunk-aligned bypass read against the stored CRCs.  The
 * bio is whole-4K aligned (gate above) and inside one chunk -> one member,
 * consecutive block indices.  Returns 0 = verified (or nothing to verify),
 * -EAGAIN = a region page is not resident and !may_block (caller defers to
 * the csum workqueue), -EBADMSG = mismatch.  A mismatch here is NOT trusted:
 * the caller re-reads through the stripe cache (recheck-then-heal), which
 * both absorbs a benign race with an in-flight write and drives the real
 * heal machinery on genuine rot -- so no warning is logged here. */
static int raidkm_csum_verify_abio(struct r5conf *conf, struct bio *bio,
				   bool may_block)
{
	int dd_idx, member;
	sector_t msec = raid5_compute_sector(conf, bio->bi_iter.bi_sector, 0,
					     &dd_idx, NULL);
	unsigned long blk = raidkm_csum_blkidx(conf, msec);
	unsigned int done = 0;
	struct bvec_iter iter;
	struct bio_vec bvl;
	u32 crc = 0, want;
	void *addr;

	if (raidkm_csum_rederive(conf))
		return 0;			/* resync window: CRCs stale */

	/* CRCs are keyed by PHYSICAL disk; on declustered arrays that is the
	 * mapped/redirected member the bypass read was served from, not the
	 * in-group slot (identity when !conf->dcl). */
	member = raidkm_dcl_read_pdisk(conf, bio->bi_iter.bi_sector, msec,
				       dd_idx);

	bio_for_each_segment(bvl, bio, iter) {
		unsigned int off = 0, len = bvl.bv_len;

		addr = bvec_kmap_local(&bvl);
		while (len) {
			unsigned int n = min_t(unsigned int, len,
					       RAID5_STRIPE_SIZE(conf) - done);

			crc = raidkm_crc32c(crc, addr + off, n);
			done += n;
			off += n;
			len -= n;
			if (done < RAID5_STRIPE_SIZE(conf))
				continue;
			done = 0;
			crc = raidkm_csum_fold(crc);
			if (may_block) {
				struct raidkm_csum_shard *s =
					raidkm_csum_shard_for(conf->csum, blk);
				int hit;

				mutex_lock(&s->lock);
				hit = raidkm_csum_expected(s, member, blk, &want);
				mutex_unlock(&s->lock);
				if (hit && crc != want)
					goto bad;
			} else {
				int hit = raidkm_csum_peek(conf, member, blk,
							   &want);

				if (hit < 0) {
					kunmap_local(addr);
					return -EAGAIN;
				}
				if (hit && crc != want)
					goto bad;
			}
			crc = 0;
			blk++;
		}
		kunmap_local(addr);
	}
	return 0;
bad:
	kunmap_local(addr);
	return -EBADMSG;
}

/* Deferred bypass verify: a region page was not resident at completion, so the
 * fetch (which may block) moves to the csum workqueue.  The worker owns the
 * bio from here: verified -> bio_endio; mismatch -> stripe-cache recheck. */
struct raidkm_csum_abio {
	struct work_struct	work;
	struct r5conf		*conf;
	struct bio		*raid_bio;
};

static void raidkm_csum_abio_fn(struct work_struct *w)
{
	struct raidkm_csum_abio *ab =
		container_of(w, struct raidkm_csum_abio, work);
	struct r5conf *conf = ab->conf;
	struct bio *bio = ab->raid_bio;

	kfree(ab);
	if (raidkm_csum_verify_abio(conf, bio, true)) {
		add_bio_to_retry(bio, conf);	/* recheck via stripe cache;
						 * retry_aligned_read drops
						 * active_aligned_reads */
		return;
	}
	bio_endio(bio);
	if (atomic_dec_and_test(&conf->active_aligned_reads))
		wake_up(&conf->wait_for_quiescent);
}

static bool raidkm_csum_abio_defer(struct r5conf *conf, struct bio *raid_bio)
{
	struct raidkm_csum_abio *ab = kzalloc(sizeof(*ab), GFP_ATOMIC);

	if (!ab)
		return false;
	ab->conf = conf;
	ab->raid_bio = raid_bio;
	INIT_WORK(&ab->work, raidkm_csum_abio_fn);
	queue_work(conf->csum->abio_wq, &ab->work);
	return true;
}

/*
 *  The "raid5_align_endio" should check if the read succeeded and if it
 *  did, call bio_endio on the original bio (having bio_put the new bio
 *  first).
 *  If the read failed..
 */
static void raid5_align_endio(struct bio *bi)
{
	struct bio *raid_bi = bi->bi_private;
	struct md_rdev *rdev = (void *)raid_bi->bi_next;
	struct mddev *mddev = rdev->mddev;
	struct r5conf *conf = mddev->private;
	blk_status_t error = bi->bi_status;

	bio_put(bi);
	raid_bi->bi_next = NULL;
	rdev_dec_pending(rdev, conf->mddev);

	if (!error) {
		if (conf->csum) {
			switch (raidkm_csum_verify_abio(conf, raid_bi, false)) {
			case 0:
				break;		/* verified inline: hot path */
			case -EAGAIN:		/* region page not resident */
				if (raidkm_csum_abio_defer(conf, raid_bi))
					return;	/* worker finishes the bio */
				fallthrough;	/* GFP_ATOMIC failed */
			default:		/* mismatch: recheck + heal
						 * through the stripe cache */
				add_bio_to_retry(raid_bi, conf);
				return;		/* active_aligned_reads held;
						 * retry_aligned_read drops it */
			}
		}
		bio_endio(raid_bi);
		if (atomic_dec_and_test(&conf->active_aligned_reads))
			wake_up(&conf->wait_for_quiescent);
		return;
	}

	pr_debug("raid5_align_endio : io error...handing IO for a retry\n");

	add_bio_to_retry(raid_bi, conf);
}

static int raid5_read_one_chunk(struct mddev *mddev, struct bio *raid_bio)
{
	struct r5conf *conf = mddev->private;
	struct bio *align_bio;
	struct md_rdev *rdev;
	sector_t sector, end_sector;
	int dd_idx, pdisk, seq;
	bool did_inc;

	if (!in_chunk_boundary(mddev, raid_bio)) {
		pr_debug("%s: non aligned\n", __func__);
		return 0;
	}

	/*
	 * The caller's bypass gate (reshape_position == MaxSector) is a
	 * TOCTOU against raid5_start_reshape: the geometry switch runs under
	 * gen_lock AFTER the gate was read, and this mapping is computed with
	 * previous=0 — a read slipping through the arm window maps a logical
	 * sector with the NEW geometry while the array is entirely
	 * un-migrated, returning some OTHER chunk's bytes (observed: fio
	 * verify hdr_fail within ~ms of a shrink start; every dump decoded to
	 * new-map(sector) == old-map(other sector), same row + disk).  The
	 * stripe path is protected by the same seqcount; give the bypass the
	 * identical bracket and fall back to the stripe path (which
	 * re-classifies against the armed frontier) if the geometry moved
	 * under us.  active_aligned_reads can't help here — it is only
	 * incremented below, after the mapping.
	 *
	 * The seqcount alone is NOT enough: raid5_start_reshape assigns
	 * mddev->reshape_position (the caller's gate) many lines AFTER the
	 * seqcount-protected switch, so a read arriving in between sees a
	 * STALE MaxSector gate and a stable-but-NEW geometry — same
	 * misdirection, no retry.  conf->reshape_progress is armed INSIDE
	 * the switch, so checking it under the same seqcount closes both
	 * windows: a stable snapshot either shows the pre-switch conf
	 * (progress == MaxSector, all-old mapping — correct) or sends us to
	 * the stripe path.
	 */
	seq = read_seqcount_begin(&conf->gen_lock);

	if (conf->reshape_progress != MaxSector)
		return 0;	/* mid-arm: outer gate read a stale position */

	sector = raid5_compute_sector(conf, raid_bio->bi_iter.bi_sector, 0,
				      &dd_idx, NULL);
	end_sector = sector + bio_sectors(raid_bio);

	if (r5c_big_stripe_cached(conf, sector))
		return 0;

	/* declustered: dd_idx is the in-group slot; the member holding it is
	 * the mapped (and possibly redirected) physical pool disk */
	pdisk = raidkm_dcl_read_pdisk(conf, raid_bio->bi_iter.bi_sector,
				      sector, dd_idx);

	if (read_seqcount_retry(&conf->gen_lock, seq))
		return 0;

	rdev = conf->disks[pdisk].replacement;
	if (!rdev || test_bit(Faulty, &rdev->flags) ||
	    rdev->recovery_offset < end_sector) {
		rdev = conf->disks[pdisk].rdev;
		if (!rdev)
			return 0;
		if (test_bit(Faulty, &rdev->flags) ||
		    !(test_bit(In_sync, &rdev->flags) ||
		      rdev->recovery_offset >= end_sector))
			return 0;
	}

	atomic_inc(&rdev->nr_pending);

	if (rk_has_badblock(rdev, sector, bio_sectors(raid_bio))) {
		rdev_dec_pending(rdev, mddev);
		return 0;
	}

	md_account_bio(mddev, &raid_bio);
	raid_bio->bi_next = (void *)rdev;

	align_bio = bio_alloc_clone(rdev->bdev, raid_bio, GFP_NOIO,
				    &mddev->bio_set);
	align_bio->bi_end_io = raid5_align_endio;
	align_bio->bi_private = raid_bio;
	align_bio->bi_iter.bi_sector = sector;

	/* No reshape active, so we can trust rdev->data_offset */
	align_bio->bi_iter.bi_sector += rdev->data_offset;

	did_inc = false;
	if (conf->quiesce == 0) {
		atomic_inc(&conf->active_aligned_reads);
		did_inc = true;
	}
	/* need a memory barrier to detect the race with raid5_quiesce() */
	if (!did_inc || smp_load_acquire(&conf->quiesce) != 0) {
		/* quiesce is in progress, so we need to undo io activation and wait
		 * for it to finish
		 */
		if (did_inc && atomic_dec_and_test(&conf->active_aligned_reads))
			wake_up(&conf->wait_for_quiescent);
		spin_lock_irq(&conf->device_lock);
		wait_event_lock_irq(conf->wait_for_quiescent, conf->quiesce == 0,
				    conf->device_lock);
		atomic_inc(&conf->active_aligned_reads);
		spin_unlock_irq(&conf->device_lock);
	}

	mddev_trace_remap(mddev, align_bio, raid_bio->bi_iter.bi_sector);
	submit_bio_noacct(align_bio);
	return 1;
}

static struct bio *chunk_aligned_read(struct mddev *mddev, struct bio *raid_bio)
{
	struct bio *split;
	sector_t sector = raid_bio->bi_iter.bi_sector;
	unsigned chunk_sects = mddev->chunk_sectors;
	unsigned sectors = chunk_sects - (sector & (chunk_sects-1));

	if (sectors < bio_sectors(raid_bio)) {
		struct r5conf *conf = mddev->private;
		split = bio_split(raid_bio, sectors, GFP_NOIO, &conf->bio_split);
		bio_chain(split, raid_bio);
		submit_bio_noacct(raid_bio);
		raid_bio = split;
	}

	if (!raid5_read_one_chunk(mddev, raid_bio))
		return raid_bio;

	return NULL;
}

/*
 * --- native checksum in the row layer ---------------------------------
 *
 * The row layer works outside the stripe cache, so it has to do for itself
 * the two things the stripe path does through ops_run_io() and
 * raidkm_csum_verify_stripe(): CRC-check every block it reads out of a
 * member, and store a CRC for every block it writes.  Without that, turning
 * the row layer on would quietly retire the integrity guarantee on exactly
 * the paths that need it most — a degraded read and a rebuild are where a
 * silently rotted survivor does its damage.
 *
 * Both row paths run in sleepable context — the row-read workqueue and the
 * sync thread — so they call the blocking lookup directly and need none of
 * the -EAGAIN/defer dance raidkm_csum_verify_abio() does from endio.
 *
 * CRCs are keyed by PHYSICAL member.  On a declustered array that is the
 * same disk ops_run_io() keyed the stored CRC with: the row layer runs only
 * while every spare assignment is steady (raidkm_row_dcl_steady()), and in
 * the NONE and POPULATED states raidkm_dcl_redirect() does not look at
 * for_write, so the read map the row layer maps with and the write map the
 * CRC was stored under name the same disk.
 *
 * Spans handed to these helpers are whole CRC blocks by construction: a
 * degraded read rounds its folio span out with raidkm_row_csum_align(), a
 * rebuild covers exactly one chunk (a multiple of the stripe size).
 */

/* the row's folio span must cover whole CRC blocks as well as whole pages */
static inline unsigned int raidkm_row_csum_align(struct r5conf *conf)
{
	if (!conf->csum)
		return RAIDKM_PAGE_SECTORS;
	return max_t(unsigned int, RAIDKM_PAGE_SECTORS,
		     RAID5_STRIPE_SECTORS(conf));
}

static inline u32 raidkm_row_block_crc(struct r5conf *conf, const void *buf)
{
	return raidkm_csum_fold(raidkm_crc32c(0, buf, RAID5_STRIPE_SIZE(conf)));
}

/*
 * Blocks raidkm_row_csum_check() looks up under one hold of the shard lock
 * before it CRCs, with the lock dropped, those that have a stored CRC.  The
 * buffer is the caller's own, so its CRCs need no lock; only the lookups do.
 * Computing them under the lock serialised every row on one region page
 * (1022 blocks: ~32 chunks of 128 KiB) behind each other's CRC work -- a
 * declustered population's 32 workers spent most of their CPU spinning on
 * that mutex.  Looking up first keeps the old short-circuit: a block with no
 * stored CRC (never written, being discarded) is not CRC'd at all.
 */
#define RAIDKM_ROW_CSUM_BATCH	32

/*
 * Verify [asect, asect + len) of physical member `member`, whose content is
 * already in `buf`.  0 = clean, or nothing stored to check it against (an
 * absent slot means never written); -EBADMSG = a stored CRC disagrees.
 *
 * As on the aligned-read bypass, a mismatch here is NOT trusted and nothing
 * is logged: the caller drops the row to the stripe cache, which re-reads,
 * rechecks under the stripe lock and drives the heal machinery.  That both
 * absorbs a benign race with a write and keeps one warning path for rot.
 */
static int raidkm_row_csum_check(struct r5conf *conf, int member,
				 sector_t asect, const void *buf,
				 unsigned int len)
{
	unsigned long blk = raidkm_csum_blkidx(conf, asect);
	unsigned int bsize = RAID5_STRIPE_SIZE(conf), off = 0, n, i;
	u32 want[RAIDKM_ROW_CSUM_BATCH];
	DECLARE_BITMAP(have, RAIDKM_ROW_CSUM_BATCH);
	int ret = 0;

	if (!conf->csum || raidkm_csum_rederive(conf))
		return 0;		/* resync window: stored CRCs are stale */

	while (!ret && off < len) {
		struct raidkm_csum_shard *s = NULL;

		n = min_t(unsigned int, RAIDKM_ROW_CSUM_BATCH,
			  (len - off) / bsize);
		if (WARN_ON_ONCE(!n)) {
			/* spans are whole CRC blocks; a partial tail is
			 * unverified, not clean: the stripe cache checks it */
			ret = -EBADMSG;
			break;
		}
		bitmap_zero(have, RAIDKM_ROW_CSUM_BATCH);
		for (i = 0; i < n; i++, blk++) {
			struct raidkm_csum_shard *ns =
				raidkm_csum_shard_for(conf->csum, blk);

			/* consecutive blocks share a shard until the region
			 * page changes: the mutex once per page per batch */
			if (ns != s) {
				if (s)
					mutex_unlock(&s->lock);
				s = ns;
				mutex_lock(&s->lock);
			}
			if (raidkm_csum_expected(s, member, blk, &want[i]))
				__set_bit(i, have);
		}
		if (s)
			mutex_unlock(&s->lock);
		/* a CRC stored since the lookup is a write racing this read:
		 * the mismatch is not trusted (see above) */
		for_each_set_bit(i, have, n) {
			if (raidkm_row_block_crc(conf, buf + off + i * bsize) !=
			    want[i]) {
				ret = -EBADMSG;
				break;
			}
		}
		off += n * bsize;
	}
	return ret;
}

/*
 * Store the CRCs for a span the row layer is about to write, the way
 * ops_run_io() does at write issue: before the bio goes out, so the cache is
 * authoritative the moment the data can be read back.  Non-faulting (resident
 * slot or the shard's pending xarray), so it is safe anywhere.
 */
static void raidkm_row_csum_store(struct r5conf *conf, int member,
				  sector_t asect, const void *buf,
				  unsigned int len)
{
	unsigned long blk = raidkm_csum_blkidx(conf, asect), b0 = blk;
	unsigned int bsize = RAID5_STRIPE_SIZE(conf), off, shift;
	unsigned long chunk, last = ULONG_MAX;
	bool pin;

	if (!conf->csum)
		return;
	/* raidkm_csum_store()'s steps once for the span, not per block: the
	 * pin, the stores, one note, a bitmap mark per chunk it touches */
	pin = raidkm_csum_epoch_pin(conf);
	for (off = 0; off < len; off += bsize, blk++)
		raidkm_csum_store_one(conf, member, blk,
				      raidkm_row_block_crc(conf, buf + off));
	raidkm_csum_epoch_note(conf);
	shift = raidkm_csum_bmh_shift(conf->mddev);
	for (blk = b0, off = 0; off < len; off += bsize, blk++) {
		chunk = ((sector_t)blk << RAID5_STRIPE_SHIFT(conf)) >> shift;
		if (chunk != last)
			raidkm_csum_bmh_mark(conf, blk);
		last = chunk;
	}
	raidkm_csum_epoch_unpin(conf, pin);
}

/* The same for a resync's re-derived CRCs (@rederive): held against md's
 * checkpoint, not an epoch's (raidkm_csum_sync_note), once for the span. */
static void raidkm_row_csum_store_sync(struct r5conf *conf, int member,
				       sector_t asect, const void *buf,
				       unsigned int len, bool rederive)
{
	unsigned long blk = raidkm_csum_blkidx(conf, asect);
	unsigned int bsize = RAID5_STRIPE_SIZE(conf), off;

	if (!conf->csum)
		return;
	if (!rederive) {
		raidkm_row_csum_store(conf, member, asect, buf, len);
		return;
	}
	for (off = 0; off < len; off += bsize, blk++)
		raidkm_csum_store_one(conf, member, blk,
				      raidkm_row_block_crc(conf, buf + off));
	raidkm_csum_sync_note(conf);
}

/*
 * Row layer, degraded read.  In a degraded array the stock path sends every
 * read through the stripe cache: 32 stripe heads per 128 KiB chunk, each
 * reading every surviving member 4 KiB at a time.  Here a read inside one
 * chunk is served by the aligned-read bypass when its member is healthy, and
 * when its member is missing by reading the same range from k surviving
 * members in one request each and decoding once.  Anything this path cannot
 * serve safely goes back to the stripe cache.  Classic layouts and
 * declustered layouts in a steady spare state are served here, native
 * checksum included (verified above); anything else (reshape, a live
 * population/copy-back session, a write journal or PPL) falls back to the
 * stripe cache.
 */
struct raidkm_row_src {
	struct md_rdev	*rdev;
	struct folio	*folio;	/* degraded read: owned here */
	void		*addr;	/* its bytes: folio, or a rebuild set buffer */
	int		row;	/* generator row: data index, or k + parity index */
	int		member;	/* physical disk: the native-csum key */
};

/* row-wide read: one chunk of the span and where its bytes come from */
struct raidkm_row_chunk {
	struct bio		*bio;
	int			src;	/* index into src[], or -1: the decode */
};

struct raidkm_row_read {
	struct work_struct	work;
	struct r5conf		*conf;
	struct bio		*raid_bio;
	struct raidkm_row_bucket *bucket;
	int			gen0;
	atomic_t		pending;
	blk_status_t		status;
	int			k, m, target;	/* target: missing data index */
	sector_t		asect;		/* member sector the span starts at */
	unsigned int		len, skip;	/* aligned span; bio offset in it */
	struct folio		*out;		/* degraded read: owned here */
	void			*out_addr;	/* the decode's output bytes */
	struct raidkm_row_chunk	*chunks;	/* row-wide read, else NULL */
	int			nchunks;
	struct raidkm_row_src	src[];
};

/*
 * A chunk-sized buffer for the row rebuild.  A folio when the page allocator
 * has one; otherwise order-0 pages mapped contiguously, so that fragmentation
 * cannot take the row rebuild away for a chunk of up to BIO_MAX_VECS pages
 * (1 MiB at 4 KiB pages; a larger chunk has no page form).  Built once per pass
 * (raidkm_row_rb_set_get), never on the I/O path.
 */
struct raidkm_row_buf {
	void		*addr;
	struct folio	*folio;		/* folio form */
	struct page	**pages;	/* page form: nr_pages pages, vmap()ed */
	unsigned int	nr_pages;
};

static void raidkm_row_buf_free(struct raidkm_row_buf *b)
{
	unsigned int i;

	if (b->folio) {
		folio_put(b->folio);
	} else if (b->pages) {
		if (b->addr)
			vunmap(b->addr);
		for (i = 0; i < b->nr_pages; i++)
			if (b->pages[i])
				__free_page(b->pages[i]);
		kfree(b->pages);
	}
	memset(b, 0, sizeof(*b));
}

/* 0 or -ENOMEM; on failure the caller frees what was built */
static int raidkm_row_buf_alloc(struct raidkm_row_buf *b, unsigned int len)
{
	unsigned int n = DIV_ROUND_UP(len, PAGE_SIZE), i;

	if (!READ_ONCE(debug_row_rebuild_pages)) {
		/* worth a compaction attempt: this runs once per pass */
		b->folio = folio_alloc(GFP_NOIO | __GFP_NOWARN |
				       __GFP_RETRY_MAYFAIL, get_order(len));
		if (b->folio) {
			b->addr = folio_address(b->folio);
			return 0;
		}
	}
	if (n > BIO_MAX_VECS)		/* one bio per member I/O */
		return -ENOMEM;
	b->pages = kcalloc(n, sizeof(*b->pages), GFP_NOIO);
	if (!b->pages)
		return -ENOMEM;
	b->nr_pages = n;
	for (i = 0; i < n; i++) {
		b->pages[i] = alloc_page(GFP_NOIO);
		if (!b->pages[i])
			return -ENOMEM;
	}
	b->addr = vmap(b->pages, n, VM_MAP, PAGE_KERNEL);
	return b->addr ? 0 : -ENOMEM;
}

static unsigned int raidkm_row_buf_nr_vecs(const struct raidkm_row_buf *b)
{
	return b->folio ? 1 : b->nr_pages;
}

static void raidkm_row_buf_add_to_bio(struct bio *bi, struct raidkm_row_buf *b,
				      unsigned int len)
{
	unsigned int i, off;

	if (b->folio) {
		bio_add_folio_nofail(bi, b->folio, len, 0);
		return;
	}
	for (i = 0, off = 0; off < len; i++) {
		unsigned int n = min_t(unsigned int, len - off, PAGE_SIZE);

		__bio_add_page(bi, b->pages[i], n, 0);
		off += n;
	}
}

static void raidkm_row_read_free(struct raidkm_row_read *rr)
{
	int i;

	for (i = 0; i < rr->k; i++)
		if (rr->src[i].folio)
			folio_put(rr->src[i].folio);
	if (rr->out)
		folio_put(rr->out);
	kfree(rr->chunks);
	kfree(rr);
}

/* rebuild the missing data column over rr->len bytes: one inversion, one pass */
static int raidkm_row_decode(struct raidkm_row_read *rr)
{
	int k = rr->k, total = rr->k + rr->m, i, j, err = 0;
	unsigned char *a, *b, *inv, *row1, *tbls;
	unsigned char **src;

	a = kmalloc(total * k + 2 * k * k + k + k * 32, GFP_NOIO);
	/* k sources, then k + 2 work pointers for raidkm_ec_row()'s Q path */
	src = kmalloc_array(2 * k + 2, sizeof(*src), GFP_NOIO);
	if (!a || !src) {
		err = -ENOMEM;
		goto out;
	}
	b = a + total * k;
	inv = b + k * k;
	row1 = inv + k * k;
	tbls = row1 + k;

	/* the same generator raidkm_build_ec() encodes with (m == 2 included) */
	if (rr->m <= RAIDKM_VANDERMONDE_MAX_M)
		gf_gen_rs_matrix(a, total, k);
	else
		gf_gen_cauchy1_matrix(a, total, k);
	if (rr->target >= k) {
		/*
		 * Rebuilding a PARITY column (row rebuild only; a degraded
		 * read never targets one).  The sources are then the k data
		 * columns in order, so there is nothing to invert: the
		 * generator's own row for this parity index encodes it.
		 */
		for (i = 0; i < k; i++)
			if (WARN_ON_ONCE(rr->src[i].row != i)) {
				err = -EINVAL;
				goto out;
			}
		for (j = 0; j < k; j++)
			row1[j] = a[rr->target * k + j];
		goto tables;
	}
	for (i = 0; i < k; i++)
		for (j = 0; j < k; j++)
			b[i * k + j] = a[rr->src[i].row * k + j];
	if (gf_invert_matrix(b, inv, k) < 0) {
		err = -EIO;
		goto out;
	}
	for (j = 0; j < k; j++)
		row1[j] = inv[rr->target * k + j];
tables:
	for (i = 0; i < k; i++)
		src[i] = rr->src[i].addr;
	/* one data block from k - 1 data + P, or P from the data: plain XOR;
	 * Q at m == 2 from the k data rows: raid6 gen_syndrome */
	raidkm_ec_row(row1, k, src, rr->out_addr, rr->len, NULL, NULL, tbls,
		      rr->m == 2 && rr->target == k + 1, NULL, 0,
		      (void **)(src + k));
out:
	kfree(src);
	kfree(a);
	return err;
}

/*
 * Check the survivors we just read against their stored CRCs, before we spend
 * a decode on them.  `conf` is a parameter and not `rr->conf`: the rebuild
 * reuses a per-worker scratch `rr` (raidkm_row_rebuild_band()) that carries
 * only the fields the decode needs, so rr->conf is NULL there.
 */
static int raidkm_row_csum_srcs(struct r5conf *conf,
				struct raidkm_row_read *rr)
{
	int i, err;

	if (!conf->csum)
		return 0;
	for (i = 0; i < rr->k; i++) {
		err = raidkm_row_csum_check(conf, rr->src[i].member, rr->asect,
					    rr->src[i].addr,
					    rr->len);
		if (err)
			return err;
	}
	return 0;
}

/* row-wide read: copy each chunk from its source, or from the decode */
static void raidkm_row_wide_complete(struct raidkm_row_read *rr)
{
	struct r5conf *conf = rr->conf;
	sector_t cmask = conf->chunk_sectors - 1;
	int c;

	atomic64_inc(&conf->row_dread_wide);
	for (c = 0; c < rr->nchunks; c++) {
		struct raidkm_row_chunk *rc = &rr->chunks[c];
		struct bio *bio = rc->bio;
		const u8 *p = rc->src < 0 ? rr->out_addr : rr->src[rc->src].addr;
		unsigned int off = rr->skip +
				   ((bio->bi_iter.bi_sector & cmask) << 9);
		struct bvec_iter it;
		struct bio_vec bv;

		bio_for_each_segment(bv, bio, it) {
			memcpy_to_page(bv.bv_page, bv.bv_offset, p + off,
				       bv.bv_len);
			off += bv.bv_len;
		}
		bio_endio(bio);
		if (atomic_dec_and_test(&conf->active_aligned_reads))
			wake_up(&conf->wait_for_quiescent);
	}
}

static void raidkm_row_read_work(struct work_struct *work)
{
	struct raidkm_row_read *rr = container_of(work, struct raidkm_row_read,
						  work);
	struct r5conf *conf = rr->conf;
	struct bio *raid_bio = rr->raid_bio;
	const u8 *out;
	unsigned int off;
	struct bvec_iter it;
	struct bio_vec bv;
	int i;

	for (i = 0; i < rr->k; i++)
		rdev_dec_pending(rr->src[i].rdev, conf->mddev);

	/* every member read is in memory: valid iff no write touched the row */
	if (rr->status || atomic_read(&rr->bucket->inflight) ||
	    atomic_read(&rr->bucket->gen) != rr->gen0)
		goto raced;
	if (raidkm_row_csum_srcs(conf, rr))
		goto csum_bad;
	if (raidkm_row_decode(rr))
		goto raced;

	atomic64_inc(&conf->row_dread_done);
	if (rr->chunks) {
		raidkm_row_wide_complete(rr);
	} else {
		out = rr->out_addr;
		off = rr->skip;
		bio_for_each_segment(bv, raid_bio, it) {
			memcpy_to_page(bv.bv_page, bv.bv_offset, out + off,
				       bv.bv_len);
			off += bv.bv_len;
		}
		bio_endio(raid_bio);
		if (atomic_dec_and_test(&conf->active_aligned_reads))
			wake_up(&conf->wait_for_quiescent);
	}
	raidkm_row_read_free(rr);
	return;

csum_bad:
	/*
	 * A write that landed while we were verifying rewrote both the blocks
	 * and their CRCs, so re-read the row generation before calling this
	 * rot: a moved generation is the ordinary race this layer already
	 * expects.  Either way the stripe cache re-reads and rechecks — on a
	 * real mismatch it is the path that heals — this only decides which
	 * counter the row is charged to.
	 */
	if (atomic_read(&rr->bucket->gen) != rr->gen0 ||
	    atomic_read(&rr->bucket->inflight))
		goto raced;
	atomic64_inc(&conf->row_dread_csum_bad);
	goto stripe;
raced:
	atomic64_inc(&conf->row_dread_raced);
stripe:
	/* the stripe cache serves it; retry_aligned_read drops
	 * active_aligned_reads, one per chunk bio */
	if (rr->chunks) {
		for (i = 0; i < rr->nchunks; i++)
			add_bio_to_retry(rr->chunks[i].bio, conf);
	} else {
		add_bio_to_retry(raid_bio, conf);
	}
	raidkm_row_read_free(rr);
}

static void raidkm_row_read_endio(struct bio *bi)
{
	struct raidkm_row_read *rr = bi->bi_private;

	if (bi->bi_status)
		rr->status = bi->bi_status;
	bio_put(bi);
	if (atomic_dec_and_test(&rr->pending))
		queue_work(raidkm_row_wq, &rr->work);
}

/* issue @rr's k source reads over [asect, asect + len) */
static void raidkm_row_read_submit(struct mddev *mddev,
				   struct raidkm_row_read *rr)
{
	struct blk_plug plug;
	int i;

	INIT_WORK(&rr->work, raidkm_row_read_work);
	atomic_set(&rr->pending, 1);
	blk_start_plug(&plug);
	for (i = 0; i < rr->k; i++) {
		struct md_rdev *rdev = rr->src[i].rdev;
		struct bio *bi = bio_alloc_bioset(rdev->bdev, 1, REQ_OP_READ,
						  GFP_NOIO, &mddev->bio_set);

		bi->bi_iter.bi_sector = rr->asect + rdev->data_offset;
		bio_add_folio_nofail(bi, rr->src[i].folio, rr->len, 0);
		bi->bi_end_io = raidkm_row_read_endio;
		bi->bi_private = rr;
		atomic_inc(&rr->pending);
		submit_bio_noacct(bi);
	}
	blk_finish_plug(&plug);
	if (atomic_dec_and_test(&rr->pending))
		queue_work(raidkm_row_wq, &rr->work);
}

/* take an active_aligned_reads reference, waiting out a quiesce, as
 * raid5_read_one_chunk does */
static void raidkm_row_aligned_get(struct r5conf *conf)
{
	bool did_inc = false;

	if (conf->quiesce == 0) {
		atomic_inc(&conf->active_aligned_reads);
		did_inc = true;
	}
	if (!did_inc || smp_load_acquire(&conf->quiesce) != 0) {
		if (did_inc && atomic_dec_and_test(&conf->active_aligned_reads))
			wake_up(&conf->wait_for_quiescent);
		spin_lock_irq(&conf->device_lock);
		wait_event_lock_irq(conf->wait_for_quiescent, conf->quiesce == 0,
				    conf->device_lock);
		atomic_inc(&conf->active_aligned_reads);
		spin_unlock_irq(&conf->device_lock);
	}
}

/* member usable for [a0, a1) of the data area */
static bool raidkm_row_member_ok(struct md_rdev *rdev, sector_t a0, sector_t a1)
{
	return rdev && !test_bit(Faulty, &rdev->flags) &&
	       (test_bit(In_sync, &rdev->flags) || rdev->recovery_offset >= a1);
}

/*
 * Generator row i (data index i, or k + parity index) -> the PHYSICAL disk
 * that holds it for this row.  Classic: the row's parity starts at slot pd
 * and data index d sits at slot pd+m+d.  Declustered: parity sits at the
 * group tail, so the in-group slot IS i, and the disk is that slot's mapped
 * pool disk after the READ-side redirect chain (same map the aligned-read
 * bypass and the stripe path's endio lookups use).  The index, not the rdev,
 * because it is also the key native checksum stores CRCs under.
 */
static int raidkm_row_member_idx(struct r5conf *conf, sector_t logical,
				 sector_t msect, int pd, int k, int m, int i)
{
	int n = conf->raid_disks;

	if (conf->dcl)
		return raidkm_dcl_read_pdisk(conf, logical, msect, i);
	return i < k ? (pd + m + i) % n : (pd + i - k) % n;
}

/*
 * Declustered arrays are eligible only while every spare assignment is in a
 * STEADY state: NONE (no redirect) or POPULATED (redirect is a constant).
 * POPULATING and COPYING resolve per row against conf->reb_mark, which moves
 * under us while the member reads are in flight, so those sessions stay on
 * the stripe path (the population/copy-back paths themselves are phases 3-4
 * of the IU plan).
 *
 * Checked ONCE, on entry (raidkm_row_read), and that is enough -- worth
 * writing down, because the two obvious ways to doubt it both fail.  The
 * retry this read already carries is read_seqcount_retry(&conf->gen_lock),
 * and NO assignment transition writes that seqcount (only the reshape paths
 * do), so the doubt is reasonable:
 *
 *   - "a transition moves the map under an admitted read."  The only
 *     transition that changes a READ's map is the copy-from-spare rebalance
 *     (POPULATED -> COPYING), and it runs inside raid5_quiesce().  A row read
 *     in flight holds an active_aligned_reads reference
 *     (raidkm_row_aligned_get), which that quiesce waits for, so the arm
 *     cannot happen under it -- measured: mdadm --add blocked 25 s behind one
 *     deliberately stalled read.
 *   - "a read is admitted as steady, parks in raidkm_row_aligned_get() for
 *     the quiesce, and comes out into COPYING."  Probed directly, with a
 *     debug knob holding the arm's quiesce open for 8 s and a counter on
 *     exactly that condition: 0 hits in 6 runs, with and without a re-check
 *     after the get.  Not reachable.
 *
 * Arming a population (NONE -> POPULATING) takes no quiesce at all, and does
 * not need one: reb_mark is 0 there, and at mark 0 the POPULATING redirect
 * hands a read the same disk NONE does.
 *
 * tools/raidkm-test-declustered-row-transitions.sh gates the resulting
 * behaviour: off while POPULATING, live while steady and degraded, and data
 * intact across a rebalance.
 */
static bool raidkm_row_dcl_steady(struct r5conf *conf)
{
	int nreb = smp_load_acquire(&conf->nreb);	/* pairs with arm */
	int i;

	for (i = 0; i < nreb; i++) {
		int st = READ_ONCE(conf->reb[i].state);

		if (st != RKDCL_ASSIGN_NONE && st != RKDCL_ASSIGN_POPULATED)
			return false;
	}
	return true;
}

/* serve a one-chunk read whose member is missing; 0 = not served */
static int raidkm_row_dread_one(struct mddev *mddev, struct bio *raid_bio)
{
	struct r5conf *conf = mddev->private;
	int n = conf->raid_disks, m = conf->m, k = n - m;
	struct raidkm_row_read *rr;
	struct raidkm_row_bucket *b;
	sector_t logical = raid_bio->bi_iter.bi_sector;
	sector_t msect, a0, a1, row;
	unsigned int len, order, align;
	struct md_rdev *tgt;
	int dd_idx, pd, target, group = 0, i, nsrc = 0, seq, tgt_idx;

	if (!in_chunk_boundary(mddev, raid_bio))
		return 0;
	seq = read_seqcount_begin(&conf->gen_lock);
	if (conf->reshape_progress != MaxSector)
		return 0;
	msect = raid5_compute_sector(conf, logical, 0, &dd_idx, NULL);
	if (conf->dcl) {
		/* per-group code word; dd_idx is the in-group slot */
		k = conf->dcl->k;
		m = conf->dcl->m;
		pd = k;
		target = dd_idx;
		group = raidkm_dcl_group_of(conf, logical, 0);
	} else {
		/* the row's parity starts at slot pd; data index d sits at
		 * pd+m+d */
		row = msect >> ilog2(conf->chunk_sectors);
		pd = conf->rotating ? n - 1 - (int)sector_div(row, n) : k;
		target = (dd_idx - pd - m + 2 * n) % n;
	}
	/* with native csum on, the span must also cover whole CRC blocks, so
	 * that everything read and everything decoded can be checked */
	align = raidkm_row_csum_align(conf);
	a0 = msect & ~((sector_t)align - 1);
	a1 = round_up(msect + bio_sectors(raid_bio), (sector_t)align);
	len = (a1 - a0) << 9;
	if (target >= k)
		return 0;
	/* the target's member (and, on a declustered array, every source's)
	 * is mapped under the same seqcount window as the sector itself */
	tgt_idx = raidkm_row_member_idx(conf, logical, msect, pd, k, m, target);
	tgt = conf->disks[tgt_idx].rdev;
	if (read_seqcount_retry(&conf->gen_lock, seq))
		return 0;
	if (raidkm_row_member_ok(tgt, a0, a1))
		return 0;	/* member present: bypass or stripe cache */

	rr = kzalloc(struct_size(rr, src, k), GFP_NOIO);
	if (!rr)
		return 0;
	rr->k = k;
	rr->m = m;
	for (i = 0; i < k + m && nsrc < k; i++) {
		int idx = raidkm_row_member_idx(conf, logical, msect,
						pd, k, m, i);
		struct md_rdev *rdev = conf->disks[idx].rdev;

		if (i == target || !raidkm_row_member_ok(rdev, a0, a1))
			continue;
		atomic_inc(&rdev->nr_pending);
		if (rk_has_badblock(rdev, a0, a1 - a0)) {
			rdev_dec_pending(rdev, mddev);
			continue;
		}
		rr->src[nsrc].rdev = rdev;
		rr->src[nsrc].row = i;
		rr->src[nsrc].member = idx;
		nsrc++;
	}
	if (nsrc < k)
		goto decline;

	b = raidkm_row_bucket(conf, msect, group);
	rr->gen0 = atomic_read(&b->gen);
	if (atomic_read(&b->inflight))
		goto decline;		/* hot row: leave it to the stripe cache */

	order = get_order(len);
	for (i = 0; i < k; i++) {
		rr->src[i].folio = folio_alloc(GFP_NOIO | __GFP_NOWARN, order);
		if (!rr->src[i].folio)
			goto decline;
		rr->src[i].addr = folio_address(rr->src[i].folio);
	}
	rr->out = folio_alloc(GFP_NOIO | __GFP_NOWARN, order);
	if (!rr->out)
		goto decline;
	rr->out_addr = folio_address(rr->out);

	/* quiesce accounting, as raid5_read_one_chunk */
	raidkm_row_aligned_get(conf);
	/* a quiesce may have been a reshape starting: the mapping must still hold */
	if (conf->reshape_progress != MaxSector ||
	    read_seqcount_retry(&conf->gen_lock, seq)) {
		if (atomic_dec_and_test(&conf->active_aligned_reads))
			wake_up(&conf->wait_for_quiescent);
		goto decline;
	}

	rr->conf = conf;
	rr->bucket = b;
	rr->target = target;
	rr->asect = a0;
	rr->len = len;
	rr->skip = (msect - a0) << 9;
	md_account_bio(mddev, &raid_bio);
	rr->raid_bio = raid_bio;
	raidkm_row_read_submit(mddev, rr);
	return 1;

decline:
	for (i = 0; i < nsrc; i++)
		rdev_dec_pending(rr->src[i].rdev, mddev);
	raidkm_row_read_free(rr);
	return 0;
}

/*
 * Serve a degraded read that spans several chunks of ONE row (declustered: of
 * one group of a row) and misses exactly one of them.  Decoding the missing
 * chunk reads the row's k survivors, and those already hold every healthy
 * data chunk of the row at the same member sectors -- so bypassing the healthy
 * chunks as well, as the per-chunk path does, reads them twice: 1.7x survivor
 * reads at 8+2, which on bandwidth-bound NVMe cost 37% of degraded read
 * throughput (stock md reads each survivor block once).  Read the row once
 * instead, and copy each chunk from its source or from the decode.
 *
 * Two missing chunks in the span would need two decodes; such a bio keeps the
 * per-chunk path.  The span is split per chunk before any I/O, so each piece
 * keeps the one-chunk contract the fallback relies on (retry_aligned_read
 * maps a single chunk) and holds its own active_aligned_reads reference.
 * 0 = not served, bio untouched.
 */
#define RAIDKM_ROW_WIDE_MAX	64	/* chunks per span; a longer bio re-enters */

static int raidkm_row_dread_wide(struct mddev *mddev, struct bio *raid_bio)
{
	struct r5conf *conf = mddev->private;
	unsigned int cs = conf->chunk_sectors, shift = ilog2(cs);
	int n = conf->raid_disks, m = conf->m, k = n - m;
	sector_t start = raid_bio->bi_iter.bi_sector;
	sector_t l0 = (start >> shift) << shift;
	sector_t end, row, rowm = 0, a0 = 0, a1 = 0;
	int dix[RAIDKM_ROW_WIDE_MAX];
	struct raidkm_row_read *rr;
	struct raidkm_row_bucket *b;
	unsigned int align, len, order;
	int nc, c, i, seq, pd = 0, group = 0, target = -1, tc = -1, nsrc = 0;

	if (conf->dcl) {
		k = conf->dcl->k;
		m = conf->dcl->m;
	}
	if (conf->prev_chunk_sectors != cs)
		return 0;
	/* a row's (group's) k data chunks are logically contiguous */
	row = start >> shift;
	end = l0 + ((sector_t)(k - sector_div(row, k)) << shift);
	end = min(end, bio_end_sector(raid_bio));
	nc = min_t(sector_t, DIV_ROUND_UP_SECTOR_T(end - l0, cs),
		   RAIDKM_ROW_WIDE_MAX);
	if (nc < 2)
		return 0;
	end = min(end, l0 + ((sector_t)nc << shift));

	seq = read_seqcount_begin(&conf->gen_lock);
	if (conf->reshape_progress != MaxSector)
		return 0;
	align = raidkm_row_csum_align(conf);
	for (c = 0; c < nc; c++) {
		sector_t l = l0 + ((sector_t)c << shift), ms;
		int dd_idx, cpd, grp = 0, d, idx;

		ms = raid5_compute_sector(conf, l, 0, &dd_idx, NULL);
		if (conf->dcl) {
			cpd = k;
			d = dd_idx;
			grp = raidkm_dcl_group_of(conf, l, 0);
		} else {
			row = ms >> shift;
			cpd = conf->rotating ? n - 1 - (int)sector_div(row, n) : k;
			d = (dd_idx - cpd - m + 2 * n) % n;
		}
		if (c == 0) {
			rowm = ms;
			pd = cpd;
			group = grp;
			a0 = rowm & ~((sector_t)align - 1);
			a1 = round_up(rowm + cs, (sector_t)align);
		} else if (ms != rowm || cpd != pd || grp != group) {
			return 0;	/* not one code word after all */
		}
		if (d >= k)
			return 0;
		dix[c] = d;
		idx = raidkm_row_member_idx(conf, l, ms, pd, k, m, d);
		if (raidkm_row_member_ok(conf->disks[idx].rdev, a0, a1))
			continue;
		if (target >= 0)
			return 0;	/* two decodes: per-chunk path */
		target = d;
		tc = c;
	}
	if (target < 0 || read_seqcount_retry(&conf->gen_lock, seq))
		return 0;

	rr = kzalloc(struct_size(rr, src, k), GFP_NOIO);
	if (!rr)
		return 0;
	rr->k = k;
	rr->m = m;
	rr->chunks = kmalloc_array(nc, sizeof(*rr->chunks), GFP_NOIO);
	if (!rr->chunks)
		goto decline;
	for (i = 0; i < k + m && nsrc < k; i++) {
		int idx = raidkm_row_member_idx(conf, l0, rowm, pd, k, m, i);
		struct md_rdev *rdev = conf->disks[idx].rdev;

		if (i == target || !raidkm_row_member_ok(rdev, a0, a1))
			continue;
		atomic_inc(&rdev->nr_pending);
		if (rk_has_badblock(rdev, a0, a1 - a0)) {
			rdev_dec_pending(rdev, mddev);
			continue;
		}
		rr->src[nsrc].rdev = rdev;
		rr->src[nsrc].row = i;
		rr->src[nsrc].member = idx;
		nsrc++;
	}
	if (nsrc < k)
		goto decline;
	/* every healthy chunk of the span must be served by one of the sources */
	for (c = 0; c < nc; c++) {
		rr->chunks[c].bio = NULL;
		rr->chunks[c].src = -1;
		if (c == tc)
			continue;
		for (i = 0; i < k; i++)
			if (rr->src[i].row == dix[c])
				rr->chunks[c].src = i;
		if (rr->chunks[c].src < 0)
			goto decline;
	}

	b = raidkm_row_bucket(conf, rowm, group);
	rr->gen0 = atomic_read(&b->gen);
	if (atomic_read(&b->inflight))
		goto decline;		/* hot row: leave it to the stripe cache */

	len = (a1 - a0) << 9;
	order = get_order(len);
	for (i = 0; i < k; i++) {
		rr->src[i].folio = folio_alloc(GFP_NOIO | __GFP_NOWARN, order);
		if (!rr->src[i].folio)
			goto decline;
		rr->src[i].addr = folio_address(rr->src[i].folio);
	}
	rr->out = folio_alloc(GFP_NOIO | __GFP_NOWARN, order);
	if (!rr->out)
		goto decline;
	rr->out_addr = folio_address(rr->out);

	raidkm_row_aligned_get(conf);
	/* a quiesce may have been a reshape starting: the mapping must still hold */
	if (conf->reshape_progress != MaxSector ||
	    read_seqcount_retry(&conf->gen_lock, seq)) {
		if (atomic_dec_and_test(&conf->active_aligned_reads))
			wake_up(&conf->wait_for_quiescent);
		goto decline;
	}
	/* one reference per chunk bio: each completes, or is retried, alone */
	atomic_add(nc - 1, &conf->active_aligned_reads);

	/* committed: the tail past the span re-enters, the span splits per chunk */
	if (bio_end_sector(raid_bio) > end) {
		struct bio *split = bio_split(raid_bio, end - start, GFP_NOIO,
					      &conf->bio_split);

		bio_chain(split, raid_bio);
		submit_bio_noacct(raid_bio);
		raid_bio = split;
	}
	for (c = 0; c < nc; c++) {
		struct bio *cb = raid_bio;

		if (c < nc - 1) {
			sector_t cend = l0 + ((sector_t)(c + 1) << shift);

			cb = bio_split(raid_bio,
				       cend - raid_bio->bi_iter.bi_sector,
				       GFP_NOIO, &conf->bio_split);
			bio_chain(cb, raid_bio);
		}
		md_account_bio(mddev, &cb);
		rr->chunks[c].bio = cb;
	}

	rr->conf = conf;
	rr->bucket = b;
	rr->target = target;
	rr->asect = a0;
	rr->len = len;
	rr->skip = (rowm - a0) << 9;
	rr->nchunks = nc;
	raidkm_row_read_submit(mddev, rr);
	return 1;

decline:
	for (i = 0; i < nsrc; i++)
		rdev_dec_pending(rr->src[i].rdev, mddev);
	raidkm_row_read_free(rr);
	return 0;
}

/*
 * Row layer, rebuild.  Recovering a member through the stripe cache reads
 * every survivor 4 KiB at a time and writes the spare 4 KiB at a time, in
 * whatever order the workers finish; on flash with a large indirection unit
 * both ends are below the unit.  Here one chunk — which is exactly one row —
 * is rebuilt as k chunk-sized survivor reads, one decode, and one chunk-sized
 * write to the member being rebuilt.
 *
 * The row's stripes are pinned and marked STRIPE_ROW_SYNC first, so a
 * foreground write to the row bounces on R5_Overlap and retries once the
 * chunk is done (stripe_bio_overlaps); a row with anything already in flight
 * is left to the stripe cache instead of waited for, so this never blocks
 * foreground I/O — it just declines.  Reads are untouched: they reconstruct
 * from the survivors exactly as they do while the member is missing.
 */
/*
 * Per-worker scratch, allocated once per band.  Allocating the k + 1
 * chunk-sized buffers per ROW instead costs more than the I/O does: at 128 KiB
 * they are order-5 pages, and a rebuild runs on a machine whose memory is busy
 * (on these rigs, with the ramdisk under the array), so every row paid
 * compaction.  Reusing one set per worker took the rebuild from 405 to the
 * numbers in the commit message.
 */
struct raidkm_row_sync_member {
	struct md_rdev		*rdev;
	int			slot;
};

struct raidkm_row_rb_ctx {
	struct stripe_head	**shs;
	struct raidkm_row_read	*rr;
	struct raidkm_row_buf	*buf;	/* k survivors, then the output; a
					 * resync/check: k data, the m parity
					 * chunks as read, the m as computed */
	/* a resync/check only (raidkm_row_sync_chunk): k + m of each, by
	 * generator row */
	struct raidkm_row_sync_member *sm;
	unsigned char		**src;
};

struct raidkm_row_sync {
	atomic_t		pending;
	blk_status_t		status;
	struct completion	done;
};

static void raidkm_row_sync_endio(struct bio *bi)
{
	struct raidkm_row_sync *rs = bi->bi_private;

	if (bi->bi_status)
		rs->status = bi->bi_status;
	bio_put(bi);
	if (atomic_dec_and_test(&rs->pending))
		complete(&rs->done);
}

/*
 * Claim one stripe of a row for a row rebuild or, with @reads, for a row
 * resync/check (reads bounce too): true = it was idle and is now
 * ours (STRIPE_ROW_SYNC set), false = something is using it and it was left
 * alone.  On false the caller
 * drops its reference itself and must NOT hand the stripe to
 * raidkm_row_rebuild_release(), which clears STRIPE_ROW_SYNC on whatever it
 * is given: had the stripe been busy because another claimer marked it, that
 * would clear THEIR claim and let a write into a chunk still being rebuilt.
 */
static bool __raidkm_row_claim_stripe(struct r5conf *conf,
				      struct stripe_head *sh, bool reads)
{
	bool busy = false;
	int i;

	spin_lock_irq(&sh->stripe_lock);
	if (sh->batch_head ||
	    test_bit(STRIPE_ACTIVE, &sh->state) ||
	    test_bit(STRIPE_HANDLE, &sh->state) ||
	    test_bit(STRIPE_SYNCING, &sh->state) ||
	    test_bit(STRIPE_ROW_SYNC, &sh->state) ||
	    test_bit(STRIPE_DELAYED, &sh->state))
		busy = true;
	/*
	 * A stripe waiting on a native-csum verify is not idle even though
	 * nothing is locked: the shard worker can still turn a mismatch into a
	 * heal rewrite, which handle_stripe issues internally and the ROW_SYNC
	 * write bounce therefore never sees.  Leave those rows to the stripe
	 * cache.  Reading csum_list outside its qlock is deliberately
	 * one-sided: a queue we miss is a verify that has not run yet, and the
	 * R5_CsumPending test below still catches it (the worker clears that
	 * flag only after the verdict).
	 */
	if (conf->csum && !list_empty(&sh->csum_list))
		busy = true;
	for (i = 0; !busy && i < sh->disks; i++)
		if (sh->dev[i].toread || sh->dev[i].towrite ||
		    sh->dev[i].written ||
		    test_bit(R5_LOCKED, &sh->dev[i].flags) ||
		    test_bit(R5_CsumPending, &sh->dev[i].flags))
			busy = true;
	if (!busy) {
		/* both under the lock stripe_bio_overlaps() tests them under */
		if (reads)
			set_bit(STRIPE_ROW_SYNC_RD, &sh->state);
		set_bit(STRIPE_ROW_SYNC, &sh->state);
	}
	spin_unlock_irq(&sh->stripe_lock);
	return !busy;
}

static bool raidkm_row_claim_stripe(struct r5conf *conf,
				    struct stripe_head *sh)
{
	return __raidkm_row_claim_stripe(conf, sh, false);
}

static void raidkm_row_rebuild_release(struct r5conf *conf,
				       struct stripe_head **shs, int nsh);

/*
 * Own a row for a rebuild or a resync/check: a reference on every stripe
 * head of the chunk at @sector_nr, each of them idle and marked
 * (__raidkm_row_claim_stripe; @reads: bounce reads too).  0, or -EBUSY with
 * nothing held: a stripe was in use, or none was free to take.  The
 * references are what keeps the stripe cache off the row -- a stripe is only
 * handled once its count drops to zero -- and the marks make new I/O wait for
 * the release instead of queueing on it.
 */
static int raidkm_row_claim_row(struct r5conf *conf, sector_t sector_nr,
				struct stripe_head **shs, unsigned int nsh,
				bool reads)
{
	unsigned int j;

	for (j = 0; j < nsh; j++) {
		struct stripe_head *sh;

		sh = raid5_get_active_stripe(conf, NULL,
					     sector_nr + j * RAID5_STRIPE_SECTORS(conf),
					     0, R5_GAS_NOBLOCK |
					     R5_GAS_NOQUIESCE);
		if (!sh)
			goto busy;
		if (!__raidkm_row_claim_stripe(conf, sh, reads)) {
			/* not ours: never hand it to the release */
			raid5_release_stripe(sh);
			goto busy;
		}
		shs[j] = sh;
	}
	return 0;

busy:
	raidkm_row_rebuild_release(conf, shs, nsh);
	memset(shs, 0, nsh * sizeof(*shs));
	return -EBUSY;
}

/* start counting @n chunk requests into @rs ... */
static void raidkm_row_sync_begin(struct raidkm_row_sync *rs, int n)
{
	init_completion(&rs->done);
	rs->status = 0;
	atomic_set(&rs->pending, n);
}

/* ... each of them one chunk-sized request to one member, from or into @b */
static void raidkm_row_sync_submit(struct mddev *mddev, struct md_rdev *rdev,
				   struct raidkm_row_buf *b,
				   sector_t sector_nr, unsigned int len,
				   blk_opf_t opf, struct raidkm_row_sync *rs)
{
	struct bio *bi = bio_alloc_bioset(rdev->bdev, raidkm_row_buf_nr_vecs(b),
					  opf, GFP_NOIO, &mddev->bio_set);

	bi->bi_iter.bi_sector = sector_nr + rdev->data_offset;
	raidkm_row_buf_add_to_bio(bi, b, len);
	bi->bi_end_io = raidkm_row_sync_endio;
	bi->bi_private = rs;
	submit_bio_noacct(bi);
}

/* release the row's stripes and let any bounced writer through */
static void raidkm_row_rebuild_release(struct r5conf *conf,
				       struct stripe_head **shs, int nsh)
{
	int j, i;

	for (j = 0; j < nsh; j++) {
		struct stripe_head *sh = shs[j];

		if (!sh)
			continue;
		/*
		 * Under stripe_lock, because stripe_bio_overlaps() tests the
		 * bit under it: otherwise a writer can see ROW_SYNC set, we
		 * can clear it and find no R5_Overlap to wake, and the writer
		 * then sets R5_Overlap and waits for a wakeup that no longer
		 * has anyone to deliver it — an idle stripe is never handled,
		 * so nothing else would clear the bit.
		 */
		spin_lock_irq(&sh->stripe_lock);
		clear_bit(STRIPE_ROW_SYNC_RD, &sh->state);
		if (test_and_clear_bit(STRIPE_ROW_SYNC, &sh->state))
			for (i = 0; i < sh->disks; i++)
				if (test_and_clear_bit(R5_Overlap,
						       &sh->dev[i].flags))
					wake_up_bit(&sh->dev[i].flags,
						    R5_Overlap);
		spin_unlock_irq(&sh->stripe_lock);
		raid5_release_stripe(sh);
	}
	/*
	 * A bounced read does not wait on R5_Overlap: retry_aligned_read()
	 * parks the bio in conf->retry_read_aligned and raid5d breaks out of
	 * its loop, so the wake_up_bit above reaches nobody and the bio waits
	 * for whatever happens to poke raid5d next.  Poke it here.  Reads
	 * bounce on a native-csum array and under any row resync/check
	 * (STRIPE_ROW_SYNC_RD; stripe_bio_overlaps), so this wakeup is what
	 * such a read depends on, with or without checksum.
	 */
	md_wakeup_thread(conf->mddev->thread);
}

/*
 * Rebuild one chunk-aligned row onto @target.  1 = done (the caller may
 * claim conf->chunk_sectors of progress), 0 = declined, do it the old way,
 * -EBUSY = the row could not be claimed right now (a stripe in use, or none
 * free to take): nothing was read or written, the same call may succeed a
 * moment later, and the CALLER counts the decline if it gives up.
 */
static int raidkm_row_rebuild_chunk(struct mddev *mddev, sector_t sector_nr,
				    struct md_rdev *target, int target_slot,
				    struct raidkm_row_rb_ctx *ctx)
{
	struct r5conf *conf = mddev->private;
	int n = conf->raid_disks, m = conf->m, k = n - m;
	unsigned int chunk_sectors = conf->chunk_sectors;
	unsigned int len = chunk_sectors << 9;
	unsigned int nsh = chunk_sectors / RAID5_STRIPE_SECTORS(conf);
	struct stripe_head **shs = ctx->shs;
	struct raidkm_row_read *rr = ctx->rr;
	struct raidkm_row_sync rs;
	struct blk_plug plug;
	sector_t row = sector_nr;
	bool pinned_target = false, csum_rejected = false;
	int pd, tgt_row, i, nsrc = 0, ret = 0;

	if (chunk_sectors % RAID5_STRIPE_SECTORS(conf) || nsh == 0)
		return 0;
	memset(shs, 0, nsh * sizeof(*shs));

	/* which generator row does the member being rebuilt hold for this
	 * row?  Data index d sits at slot pd+m+d, parity index p at pd+p. */
	sector_div(row, chunk_sectors);
	pd = conf->rotating ? n - 1 - (int)sector_div(row, n) : k;
	tgt_row = (target_slot - pd - m + 2 * n) % n;
	if (tgt_row >= k)		/* a parity slot: rows k.. in generator
					 * order, sources are the k data slots */
		tgt_row = k + ((target_slot - pd + n) % n);
	if (tgt_row >= k + m)
		return 0;

	/* NB: rr->conf and rr->raid_bio stay NULL here — this scratch rr only
	 * carries what the decode and the CRC check need.  Anything reached
	 * from this path must take conf as an argument. */
	rr->k = k;
	rr->m = m;
	rr->target = tgt_row;
	rr->asect = sector_nr;
	rr->len = len;
	for (i = 0; i < k; i++)
		rr->src[i].rdev = NULL;

	/* sources: the k lowest generator rows that are not the target and
	 * whose member is usable.  A parity target needs the k data rows, in
	 * order, which is what this produces (rows 0..k-1 come first). */
	for (i = 0; i < k + m && nsrc < k; i++) {
		int slot = i < k ? (pd + m + i) % n : (pd + i - k) % n;
		struct md_rdev *rdev = conf->disks[slot].rdev;

		if (i == tgt_row)
			continue;
		if (tgt_row >= k && i >= k)
			continue;	/* parity target: data rows only */
		if (!rdev || test_bit(Faulty, &rdev->flags) ||
		    !test_bit(In_sync, &rdev->flags) ||
		    rk_has_badblock(rdev, sector_nr, chunk_sectors))
			continue;
		atomic_inc(&rdev->nr_pending);
		rr->src[nsrc].rdev = rdev;
		rr->src[nsrc].row = i;
		rr->src[nsrc].member = slot;
		nsrc++;
	}
	if (nsrc < k)
		goto out_sources;
	if (rk_has_badblock(target, sector_nr, chunk_sectors))
		goto out_sources;
	/*
	 * Pin the member being rebuilt for the duration of the write.  It is
	 * by definition NOT In_sync, and raid5_remove_disk() only refuses a
	 * removal for In_sync or pinned members — without this a concurrent
	 * --remove, or a fault plus remove_and_add_spares(), frees the rdev
	 * and closes its bdev while our chunk write is in flight.
	 */
	atomic_inc(&target->nr_pending);
	pinned_target = true;

	/* own the row: every stripe must be idle, or we leave the row alone */
	ret = raidkm_row_claim_row(conf, sector_nr, shs, nsh, false);
	if (ret)
		goto out_sources;

	/* read the k survivors, one request each */
	raidkm_row_sync_begin(&rs, k);
	blk_start_plug(&plug);
	for (i = 0; i < k; i++)
		raidkm_row_sync_submit(mddev, rr->src[i].rdev, &ctx->buf[i],
				       sector_nr, len, REQ_OP_READ, &rs);
	blk_finish_plug(&plug);
	wait_for_completion_io(&rs.done);
	if (rs.status)
		goto out_stripes;
	/*
	 * Native csum: rebuilding from a silently rotted survivor writes the
	 * rot onto the spare and makes it permanent, so check every survivor
	 * before decoding from it.  A row that fails goes to the stripe cache,
	 * whose verify re-reads it, warns and drives the heal.
	 */
	if (raidkm_row_csum_srcs(conf, rr))
		goto out_csum;
	if (raidkm_row_decode(rr))
		goto out_stripes;
	/* publish the CRCs for the chunk, as ops_run_io() does at write issue.
	 * This also REPAIRS a stale stored CRC for the member: the rebuilt
	 * content is authoritative, having come from verified survivors. */
	raidkm_row_csum_store(conf, target_slot, sector_nr,
			      rr->out_addr, len);

	/* one chunk-sized write to the member being rebuilt */
	raidkm_row_sync_begin(&rs, 1);
	raidkm_row_sync_submit(mddev, target, &ctx->buf[k], sector_nr, len,
			       REQ_OP_WRITE | REQ_SYNC, &rs);
	wait_for_completion_io(&rs.done);
	if (rs.status)
		goto out_stripes;
	ret = 1;		/* counted by the band, which knows what it claims */
	goto out_stripes;

out_csum:
	atomic64_inc(&conf->row_rebuild_csum_bad);
	csum_rejected = true;		/* counted here, not as a plain decline */
out_stripes:
	raidkm_row_rebuild_release(conf, shs, nsh);
out_sources:
	for (i = 0; i < nsrc; i++)
		rdev_dec_pending(rr->src[i].rdev, mddev);
	if (pinned_target)
		rdev_dec_pending(target, mddev);
	if (!ret && !csum_rejected)
		atomic64_inc(&conf->row_rebuild_declined);
	return ret;
}

static void raidkm_row_encode(struct r5conf *conf, unsigned int len, int k,
			      int m, unsigned char **src, unsigned char **dst);

/*
 * Row-layer resync and check (sysfs rk_row_sync): one chunk-aligned row of a
 * healthy array.  The stripe cache runs a resync, a check or a repair as 32
 * stripe heads per 128 KiB chunk, each reading every member 4 KiB at a time;
 * here the row is owned as the row rebuild owns it, read as one chunk-sized
 * request per member, encoded once, and the parity on disk is compared with
 * the parity computed.
 *
 * What a difference means follows the pass, as it does in the stripe cache:
 *
 *   check   count it, write nothing.  The count goes to the caller in @mism
 *           and reaches mismatch_cnt when md's cursor claims the chunk, so a
 *           chunk checked ahead of the cursor and then thrown away is not
 *           counted twice.
 *   repair, resync
 *           count it here, and rewrite every parity chunk that differs, whole.
 *           (Once repaired a row does not differ again, so here the count is
 *           exact where it is taken.)
 *
 * mismatch_cnt keeps the stripe cache's unit: one stripe-size block of the
 * row whose parity differs adds RAID5_STRIPE_SECTORS, whichever and however
 * many of its parities do.
 *
 * Native checksum follows raidkm_csum_rederive().  A check or a repair
 * verifies all k + m chunks against the stored CRCs, and a row that fails
 * goes to the stripe cache, which re-reads it, warns and heals.  An automatic
 * resync has stale CRCs to replace: it stores them for the row as it now is.
 *
 * Foreground I/O: the row's stripes are claimed with STRIPE_ROW_SYNC_RD, so
 * writes AND reads through the stripe cache wait for the chunk, and a row
 * with anything in flight is left alone (-EBUSY).  Rewriting parity under the
 * cache makes any parity page cached in the row's stripes stale -- an RMW
 * that started from one would put the old error back -- so those are dropped
 * before the write goes out.
 *
 * Returns as raidkm_row_rebuild_chunk(): 1 = done, 0 = declined (a member not
 * plainly healthy here, an I/O error, a CRC that disagrees: the stripe cache
 * has the retry, bad-block and heal logic), -EBUSY = try again.
 */
static int raidkm_row_sync_chunk(struct mddev *mddev, sector_t sector_nr,
				 struct raidkm_row_rb_ctx *ctx, u32 *mism)
{
	struct r5conf *conf = mddev->private;
	int n = conf->raid_disks, m = conf->m, k = n - m;
	unsigned int chunk_sectors = conf->chunk_sectors;
	unsigned int len = chunk_sectors << 9;
	unsigned int bsize = RAID5_STRIPE_SIZE(conf);
	unsigned int nsh = chunk_sectors / RAID5_STRIPE_SECTORS(conf);
	bool check = test_bit(MD_RECOVERY_CHECK, &mddev->recovery);
	bool rederive = conf->csum && raidkm_csum_rederive(conf);
	struct raidkm_row_sync_member *sm = ctx->sm;
	struct stripe_head **shs = ctx->shs;
	unsigned char **src = ctx->src;
	struct raidkm_row_sync rs;
	struct blk_plug plug;
	sector_t row = sector_nr;
	unsigned long bad = 0;		/* parity indices that differ */
	unsigned int off, nmis = 0;
	bool csum_rejected = false;
	int pd, i, j, p, pinned = 0, ret = 0;

	*mism = 0;
	if (chunk_sectors % RAID5_STRIPE_SECTORS(conf) || nsh == 0 ||
	    m > BITS_PER_LONG || !sm || !src)
		goto out_members;
	memset(shs, 0, nsh * sizeof(*shs));

	/* the members by generator row: data index d sits at slot pd+m+d,
	 * parity index p at pd+p -- all of them healthy, or the row is not
	 * ours */
	sector_div(row, chunk_sectors);
	pd = conf->rotating ? n - 1 - (int)sector_div(row, n) : k;
	for (i = 0; i < k + m; i++) {
		int slot = i < k ? (pd + m + i) % n : (pd + i - k) % n;
		struct md_rdev *rdev = conf->disks[slot].rdev;

		/* Blocked: the stripe path waits for it to be unblocked
		 * before it writes to it */
		if (!rdev || test_bit(Faulty, &rdev->flags) ||
		    !test_bit(In_sync, &rdev->flags) ||
		    test_bit(Blocked, &rdev->flags) ||
		    conf->disks[slot].replacement ||
		    rk_has_badblock(rdev, sector_nr, chunk_sectors))
			goto out_members;
		atomic_inc(&rdev->nr_pending);
		sm[i].rdev = rdev;
		sm[i].slot = slot;
		pinned++;
	}

	/* own the row: every stripe must be idle, or we leave the row alone */
	ret = raidkm_row_claim_row(conf, sector_nr, shs, nsh, true);
	if (ret)
		goto out_members;
	/*
	 * A window worker gets its stripes past a quiesce (R5_GAS_NOQUIESCE),
	 * and raid5_quiesce() waits for the stripes we now hold: one not yet
	 * begun waits for this row, and one that has begun is seen here,
	 * before anything is read or written (raidkm_dcl_rebuild_chunk).
	 */
	smp_mb();	/* the claims above, then the quiesce */
	if (READ_ONCE(conf->quiesce)) {
		ret = -EBUSY;
		goto out_stripes;
	}
	/* the map above and the stripe cache's must agree on where parity is */
	if (WARN_ON_ONCE(shs[0]->pd_idx != pd))
		goto out_stripes;

	/* read the k + m members, one request each */
	raidkm_row_sync_begin(&rs, k + m);
	blk_start_plug(&plug);
	for (i = 0; i < k + m; i++)
		raidkm_row_sync_submit(mddev, sm[i].rdev, &ctx->buf[i],
				       sector_nr, len, REQ_OP_READ, &rs);
	blk_finish_plug(&plug);
	wait_for_completion_io(&rs.done);
	if (rs.status)
		goto out_stripes;

	/* a check or a repair: what was read must be what was written (no-op
	 * without native checksum, and while a resync re-derives the CRCs) */
	for (i = 0; i < k + m; i++)
		if (raidkm_row_csum_check(conf, sm[i].slot, sector_nr,
					  ctx->buf[i].addr, len))
			goto out_csum;

	/* the parity this data should have, next to the parity it has */
	for (i = 0; i < k; i++)
		src[i] = ctx->buf[i].addr;
	for (p = 0; p < m; p++)
		src[k + p] = ctx->buf[k + m + p].addr;
	raidkm_row_encode(conf, len, k, m, src, src + k);

	for (p = 0; p < m; p++)
		if (memcmp(ctx->buf[k + p].addr, src[k + p], len))
			__set_bit(p, &bad);
	if (bad)
		for (off = 0; off < len; off += bsize)
			for_each_set_bit(p, &bad, m)
				if (memcmp(ctx->buf[k + p].addr + off,
					   src[k + p] + off, bsize)) {
					nmis++;
					break;
				}

	/* an automatic resync: the stored CRCs are stale, publish the row's.
	 * (A parity chunk about to be rewritten gets its own below.) */
	if (rederive) {
		for (i = 0; i < k; i++)
			raidkm_row_csum_store_sync(conf, sm[i].slot, sector_nr,
						   src[i], len, true);
		for (p = 0; p < m; p++)
			if (!test_bit(p, &bad))
				raidkm_row_csum_store_sync(conf, sm[k + p].slot,
							   sector_nr, src[k + p],
							   len, true);
	}

	if (nmis && check) {
		*mism = nmis;
		pr_warn_ratelimited("%s: mismatch sector in range %llu-%llu\n",
				    mdname(mddev),
				    (unsigned long long)sector_nr,
				    (unsigned long long)sector_nr +
				    chunk_sectors);
	} else if (nmis) {
		/* the cache's copy of the parity we are replacing: an idle
		 * stripe keeps its pages, and ours are all idle */
		for (j = 0; j < nsh; j++)
			for_each_set_bit(p, &bad, m)
				clear_bit(R5_UPTODATE,
					  &shs[j]->dev[raidkm_parity_slot(shs[j], p)].flags);

		/* one chunk-sized write to each parity member that differs,
		 * its CRCs published first, as ops_run_io() does */
		raidkm_row_sync_begin(&rs, hweight_long(bad));
		blk_start_plug(&plug);
		for_each_set_bit(p, &bad, m) {
			raidkm_row_csum_store_sync(conf, sm[k + p].slot,
						   sector_nr, src[k + p], len,
						   rederive);
			raidkm_row_sync_submit(mddev, sm[k + p].rdev,
					       &ctx->buf[k + m + p], sector_nr,
					       len, REQ_OP_WRITE | REQ_SYNC,
					       &rs);
		}
		blk_finish_plug(&plug);
		wait_for_completion_io(&rs.done);
		/* a failed write: the stripe cache redoes the chunk, and it is
		 * the one that tells md about the member */
		if (rs.status)
			goto out_stripes;
		atomic64_add((s64)nmis * RAID5_STRIPE_SECTORS(conf),
			     &mddev->resync_mismatches);
		atomic64_add(nmis, &conf->row_sync_mismatch_blocks);
		atomic64_add(hweight_long(bad), &conf->row_sync_parity_writes);
	}
	ret = 1;		/* counted by the window, which knows what it claims */
	goto out_stripes;

out_csum:
	atomic64_inc(&conf->row_sync_csum_bad);
	csum_rejected = true;		/* counted here, not as a plain decline */
out_stripes:
	raidkm_row_rebuild_release(conf, shs, nsh);
out_members:
	for (i = 0; i < pinned; i++)
		rdev_dec_pending(sm[i].rdev, mddev);
	if (!ret && !csum_rejected)
		atomic64_inc(&conf->row_sync_declined);
	return ret;
}

/*
 * Declustered population, one chunk-aligned row (sysfs rk_dcl_row_rebuild).
 *
 * The stripe path writes the spare column in RAID5_STRIPE_SIZE pieces: on
 * real NVMe that measured 6.2 KiB average against the classic row rebuild's
 * 128.0 KiB (notes/md-kmec/row-x-declustered-audit-plan-2026-09-19.md §H4).
 * This is the classic writer's mechanics — own the row, k chunk-sized
 * survivor reads, verify, one decode, one chunk-sized write — over the
 * DECLUSTERED map:
 *
 *   root   = the group column whose write-chain traverses X in this row
 *            (raidkm_dcl_chain_root; -1 = content-free, nothing to rebuild)
 *   tslot  = root % g IS the generator row: slots 0..k-1 are data indices,
 *            k..g-1 parity indices, and all the rotation lives in dcl_disk()
 *   target = the WRITE-side redirect of root's disk, i.e. the spare column
 *            this row's content belongs on
 *
 * The engine OWNS the map here rather than reading it: the mark it resolves
 * against is the one this pass advances, and the caller publishes a row's
 * granules only after the chunk write has completed.  That is why population
 * can be driven this way while a concurrent degraded row READ still has to
 * wait for assignments to be steady (raidkm_row_dcl_steady, H1).
 *
 * 1 = done (the caller may claim the whole row), RK_DCL_ROW_EMPTY = no chain
 * traverses X in this row, so there is nothing to rebuild and the caller may
 * claim it just the same, 0 = declined (leave the row to the stripe path),
 * -EBUSY = the row could not be claimed right now: nothing was read or written
 * and the same call may succeed a moment later.
 */
#define RK_DCL_ROW_EMPTY	2
static int raidkm_dcl_rebuild_chunk(struct mddev *mddev, sector_t sector_nr,
				    int X, struct raidkm_row_rb_ctx *ctx)
{
	struct r5conf *conf = mddev->private;
	unsigned int chunk_sectors = conf->chunk_sectors;
	unsigned int len = chunk_sectors << 9;
	unsigned int nsh = chunk_sectors / RAID5_STRIPE_SECTORS(conf);
	struct stripe_head **shs = ctx->shs;
	struct raidkm_row_read *rr = ctx->rr;
	struct raidkm_row_sync rs;
	struct blk_plug plug;
	struct md_rdev *target;
	struct dcl_geom *ge;
	sector_t row = sector_nr;
	bool pinned_target = false, csum_rejected = false;
	int k, g, group, root, tslot, tdisk;
	int i, j, nsrc = 0, ret = 0;

	if (chunk_sectors % RAID5_STRIPE_SECTORS(conf) || nsh == 0)
		return 0;
	memset(shs, 0, nsh * sizeof(*shs));
	sector_div(row, chunk_sectors);
	ge = raidkm_dcl_geom_for_row(conf, row);
	k = (int)ge->k;
	g = (int)ge->g;
	if (rr->k != k)			/* buffers built for another geometry */
		return 0;
	root = raidkm_dcl_chain_root(conf, row, X);
	if (root < 0)
		return RK_DCL_ROW_EMPTY;	/* no chain traverses X here:
						 * nothing to rebuild, and the
						 * caller still feeds the mark */
	group = root / g;
	tslot = root % g;

	tdisk = raidkm_dcl_redirect(conf, dcl_disk(ge, row, (u32)root), row, true);
	if (tdisk < 0 || tdisk >= conf->raid_disks || tdisk == X)
		return 0;		/* no live endpoint to write: decode row */
	target = conf->disks[tdisk].rdev;
	if (!target || test_bit(Faulty, &target->flags) ||
	    conf->disks[tdisk].replacement)
		return 0;

	/* NB: rr->conf and rr->raid_bio stay NULL here — this scratch rr only
	 * carries what the decode and the CRC check need. */
	rr->m = (int)ge->m;
	rr->target = tslot;
	rr->asect = sector_nr;
	rr->len = len;
	for (i = 0; i < k; i++)
		rr->src[i].rdev = NULL;

	/*
	 * Sources: the group's other columns, in slot order, so the k data
	 * rows come first — which is what raidkm_row_decode() requires when
	 * the target is a PARITY column (it encodes from the k data rows and
	 * has nothing to invert).  A column whose read-side redirect dead-ends
	 * on X, or lands on a member that is gone, is simply not a source:
	 * g - 1 candidates for k needed leaves m - 1 of them spare.
	 */
	for (i = 0; i < g && nsrc < k; i++) {
		struct md_rdev *rdev;
		int disk;

		if (i == tslot)
			continue;
		if (tslot >= k && i >= k)
			continue;	/* parity target: data rows only */
		disk = raidkm_dcl_redirect(conf,
					   dcl_disk(ge, row,
						    (u32)(group * g + i)),
					   row, false);
		if (disk < 0 || disk >= conf->raid_disks || disk == X)
			continue;
		rdev = conf->disks[disk].rdev;
		if (!rdev || test_bit(Faulty, &rdev->flags) ||
		    !test_bit(In_sync, &rdev->flags) ||
		    rk_has_badblock(rdev, sector_nr, chunk_sectors))
			continue;
		atomic_inc(&rdev->nr_pending);
		rr->src[nsrc].rdev = rdev;
		rr->src[nsrc].row = i;
		rr->src[nsrc].member = disk;
		nsrc++;
	}
	if (nsrc < k)
		goto out_sources;
	if (rk_has_badblock(target, sector_nr, chunk_sectors))
		goto out_sources;
	atomic_inc(&target->nr_pending);
	pinned_target = true;

	/* own the row: every stripe of THIS group must be idle */
	for (j = 0; j < nsh; j++) {
		struct stripe_head *sh;

		sh = raid5_get_active_stripe(conf, NULL,
					     sector_nr + j * RAID5_STRIPE_SECTORS(conf),
					     group, R5_GAS_NOBLOCK |
					     R5_GAS_NOQUIESCE);
		if (!sh) {
			ret = -EBUSY;
			goto out_stripes;
		}
		if (!raidkm_row_claim_stripe(conf, sh)) {
			/* not ours: never hand it to the release (it would
			 * clear another claimer's STRIPE_ROW_SYNC) */
			raid5_release_stripe(sh);
			ret = -EBUSY;
			goto out_stripes;
		}
		shs[j] = sh;
	}

	/*
	 * The target and sources above were resolved from the spare map
	 * before the row was ours, and a writer that is not md's sync thread
	 * (the look-ahead window's workers) gets its stripes past a quiesce
	 * (R5_GAS_NOQUIESCE).  The map only changes under raid5_quiesce()
	 * (raidkm_dcl_retire_all/_one), which waits for the stripes we now
	 * hold: so a quiesce not yet begun waits for this row, and one that
	 * has begun -- or a retire that finished while we resolved -- is seen
	 * here, before anything is read or written.
	 */
	smp_mb();	/* the claims above, then the quiesce and the map */
	if (READ_ONCE(conf->quiesce)) {
		ret = -EBUSY;
		goto out_stripes;
	}
	if (!raidkm_dcl_populating(conf, X))
		goto out_stripes;		/* the assignment is gone */

	/* read the k survivors, one request each */
	init_completion(&rs.done);
	rs.status = 0;
	atomic_set(&rs.pending, k);
	blk_start_plug(&plug);
	for (i = 0; i < k; i++) {
		struct md_rdev *rdev = rr->src[i].rdev;
		struct bio *bi = bio_alloc_bioset(rdev->bdev,
						  raidkm_row_buf_nr_vecs(&ctx->buf[i]),
						  REQ_OP_READ, GFP_NOIO,
						  &mddev->bio_set);

		bi->bi_iter.bi_sector = sector_nr + rdev->data_offset;
		raidkm_row_buf_add_to_bio(bi, &ctx->buf[i], len);
		bi->bi_end_io = raidkm_row_sync_endio;
		bi->bi_private = &rs;
		submit_bio_noacct(bi);
	}
	blk_finish_plug(&plug);
	wait_for_completion_io(&rs.done);
	if (rs.status)
		goto out_stripes;
	/* a silently rotted survivor would be made permanent on the spare */
	if (raidkm_row_csum_srcs(conf, rr))
		goto out_csum;
	if (raidkm_row_decode(rr))
		goto out_stripes;
	/* CRCs are keyed by the PHYSICAL disk the content lands on, which for
	 * a redirected column is the spare — the same key the stripe path's
	 * population write would have stored under. */
	raidkm_row_csum_store(conf, tdisk, sector_nr, rr->out_addr, len);

	/* one chunk-sized write to the spare column */
	{
		struct bio *bi = bio_alloc_bioset(target->bdev,
						  raidkm_row_buf_nr_vecs(&ctx->buf[k]),
						  REQ_OP_WRITE | REQ_SYNC,
						  GFP_NOIO, &mddev->bio_set);

		init_completion(&rs.done);
		rs.status = 0;
		atomic_set(&rs.pending, 1);
		bi->bi_iter.bi_sector = sector_nr + target->data_offset;
		raidkm_row_buf_add_to_bio(bi, &ctx->buf[k], len);
		bi->bi_end_io = raidkm_row_sync_endio;
		bi->bi_private = &rs;
		submit_bio_noacct(bi);
		wait_for_completion_io(&rs.done);
		if (rs.status)
			goto out_stripes;
	}
	ret = 1;
	goto out_stripes;

out_csum:
	atomic64_inc(&conf->row_rebuild_csum_bad);
	csum_rejected = true;
out_stripes:
	raidkm_row_rebuild_release(conf, shs, nsh);
out_sources:
	for (i = 0; i < nsrc; i++)
		rdev_dec_pending(rr->src[i].rdev, mddev);
	if (pinned_target)
		rdev_dec_pending(target, mddev);
	return ret;
}

/*
 * rk_row_rebuild_pace: a ceiling, in KB/s, on the row rebuild while the array
 * carries foreground I/O.  0 (the default) is off.
 *
 * md's own rate control cannot reach this path.  md_do_sync() slows a sync
 * down by waiting for mddev->recovery_active to drain (sync_speed_min is the
 * threshold above which it starts inserting that barrier, not a rate), and a
 * band reports its progress with md_done_sync() *before*
 * raid5_sync_request() returns, so recovery_active is zero at every point md
 * can look at it and the barrier is satisfied the instant it is evaluated.
 * Measured on 8+2 NVMe under a saturating 4 KiB random write: the same load
 * rebuilt 65,436 chunks at a 20 MB/s floor and 65,440 at 200 MB/s.
 * sync_speed_max still works, being rate-based (msleep).
 *
 * This knob carries its own rate rather than reading sync_speed_min, whose
 * documented sense is the opposite -- a guaranteed minimum, which an admin or
 * a distro may well have raised to mean "rebuild at least this fast".  Taking
 * it as a ceiling would then slow the rebuild by turning a knob whose name
 * promises the reverse.
 *
 * Off by default: every rebuild rate raidkm reports is an unpaced one.
 */
/* how far a pacing deadline may trail "now" before it is pulled up */
#define RK_ROW_PACE_CREDIT	(HZ / 10)
static void raidkm_row_rb_pace(struct mddev *mddev, sector_t did,
			       unsigned long started)
{
	struct r5conf *conf = mddev->private;
	int kb_per_sec = min(READ_ONCE(conf->row_rb_pace), INT_MAX / 2);
	unsigned long now = jiffies, due;
	bool busy = true;

	if (kb_per_sec <= 0 || !did) {
		WRITE_ONCE(conf->row_rb_pace_owed, false);
		return;
	}

	/*
	 * What this band should have taken at the ceiling: did/2 KiB at
	 * kb_per_sec, in jiffies -- counted from when the band STARTED, so a
	 * band that already took longer than that sleeps not at all.  (Adding
	 * the budget to the completion time instead paces to well under the
	 * rate asked for, and throttles even an array that cannot reach it:
	 * measured on 8+2 NVMe under run G, a 50 MB/s ceiling cut a 34 MiB/s
	 * rebuild to 22.6.)  The deadline also carries a remainder no single
	 * sleep paid off, so the rate converges across bands.
	 */
	/*
	 * A deadline that has fallen behind is only pulled up to within a
	 * bounded credit of "now", not to "now".  Every sleep overshoots a
	 * little (it is in jiffies), so the next band starts past the deadline;
	 * snapping the deadline forward each time threw that overshoot away
	 * instead of letting the next band repay it, and the rebuild ran at 144
	 * MB/s under a 200 MB/s ceiling (HRT, X4000) while a 50 MB/s one, with
	 * a fifth as many sleeps, reached 47.  The bound keeps an array that
	 * was idle or slow from bursting far past the ceiling afterwards.
	 */
	due = conf->row_rb_pace_due;
	if (time_before(due + RK_ROW_PACE_CREDIT, started))
		due = started - RK_ROW_PACE_CREDIT;
	due += (unsigned long)min_t(u64,
				    div_u64((u64)did * HZ, 2U * (u32)kb_per_sec),
				    5ULL * HZ);
	/*
	 * Nothing owed.  The usual case is a rate the array cannot reach at
	 * all, and leaving here without even reading the array's I/O counters
	 * is what makes the knob free when it has nothing to do (reading them
	 * per band cost 3-11% of the rebuild rate on 8+2 NVMe).
	 */
	if (!time_after(due, now)) {
		conf->row_rb_pace_due = due;
		WRITE_ONCE(conf->row_rb_pace_owed, false);
		return;
	}
	/*
	 * Foreground I/O enters through the array's gendisk; the engine's own
	 * reads and writes go straight to the members, so the array's sector
	 * counter moves for user I/O only, and an idle array is free to outrun
	 * the ceiling.  md only accounts those bios while the array's queue
	 * has iostats enabled (md_account_bio -> bio_start_io_acct), and a
	 * dm-raid array has no gendisk at all; in both cases we cannot tell an
	 * idle array from a busy one, so the ceiling simply always applies --
	 * which is the safe reading of a knob someone turned on.
	 */
	if (mddev->gendisk && blk_queue_io_stat(mddev->gendisk->queue)) {
		u64 fg = part_stat_read_accum(mddev->gendisk->part0, sectors);

		busy = fg != conf->row_rb_pace_fg;
		conf->row_rb_pace_fg = fg;
	}
	if (!busy) {
		conf->row_rb_pace_due = now;
		WRITE_ONCE(conf->row_rb_pace_owed, false);
		return;
	}
	conf->row_rb_pace_due = due;
	WRITE_ONCE(conf->row_rb_pace_owed, true);
}

/*
 * Pay the pacing debt the previous step ran up -- at the START of the next
 * step, not at the end of that one.  A row step reports its progress with
 * md_done_sync() before raid5_sync_request() returns, and md adds the step to
 * recovery_active only after it has returned, so between the two the counter
 * is NEGATIVE.  status_resync() reads that as "more in flight than the cursor
 * has covered" and prints the start-of-sync position, and a pacer that sleeps
 * right there spends nearly all of its time in that state: /proc/mdstat read
 * position 1 in 14 of 16 and 16 of 16 samples on HRT's paced runs.  Here the
 * previous step is fully accounted, so the position is the true cursor.
 */
static void raidkm_row_rb_pace_wait(struct mddev *mddev)
{
	struct r5conf *conf = mddev->private;
	unsigned long due = conf->row_rb_pace_due;

	if (!READ_ONCE(conf->row_rb_pace_owed))
		return;
	WRITE_ONCE(conf->row_rb_pace_owed, false);
	/* the debt is at most one band's budget: a deadline left behind by a
	 * pass that ended, or by the knob being turned off, must not be read as
	 * "sleep until jiffies wraps back round to it" */
	if (time_after(due, jiffies + 5 * HZ))
		return;
	/* Sleep in slices: a stop, a failure or a quiesce must not be left
	 * waiting on a band that already finished its I/O. */
	while (time_before(jiffies, due) && !conf->quiesce &&
	       !test_bit(MD_RECOVERY_INTR, &mddev->recovery))
		schedule_timeout_uninterruptible(
			min_t(unsigned long, due - jiffies, HZ / 5));
}

/*
 * A band of consecutive rows, rebuilt in parallel.  One row at a time is
 * latency-bound (submit k reads, wait, decode, write, wait) and leaves the
 * CPU idle, so a sync step takes a band and hands its rows to a few workers,
 * the same shape the declustered copy-back band uses.  Rows are independent:
 * each owns its own stripes, buffers and member I/O.
 *
 * Progress is claimed for the longest PREFIX of rows that succeeded, so a row
 * that declined (busy, badblock, allocation failure) simply ends the band and
 * is retried by the stripe path on the next call — md's cursor never passes a
 * row that was not rebuilt.
 */
#define RK_ROW_REBUILD_BAND_MIN	16	/* rows per sync step, floor */
#define RK_ROW_REBUILD_BAND_MAX	128	/* ... and ceiling */
#define RK_ROW_REBUILD_BAND_PER_WK 2	/* ... and how many rows each worker takes */
/*
 * Rows rebuilt in parallel within a band.  Each worker waits on its row's k
 * survivor reads and one member write, so at flash latency the rebuild rate
 * follows this count until the member being rebuilt is the limit: 8+2 on GCP
 * local NVMe, 279 MiB/s with 4, 387 with 8, 385 with 16 (one member's write
 * rate).  RK_ROW_RB_BUDGET still trims it on wide or large-chunk arrays.
 *
 * This is the default for sysfs rk_row_rebuild_workers.  Raising it is the
 * dial for rebuild against foreground bandwidth: under a saturating foreground
 * load a row's round trip is what limits the rebuild (2.6 ms idle on GCP local
 * NVMe against 36-40 ms under a 4 KiB random write at 100k IOPS), so the share
 * of the device the rebuild wins follows the number of rows in flight.
 */
/* rows in flight.  16, not 8: on HRT's X4000 it rebuilt a third faster under
 * a sequential read (899 / 912 against 655-709 MB/s) at no cost to the read,
 * and the stripe-cache rule in raidkm_row_rb_set_get() bounds what it holds */
#define RK_ROW_REBUILD_WORKERS	16
#define RK_ROW_REBUILD_WORKERS_MAX 64
/*
 * Rows in flight for a declustered population: the default for sysfs
 * rk_dcl_row_rebuild_workers, kept apart from the classic rebuild's count.
 * A population reads and writes across the whole pool rather than one
 * member, so it has the spindles for more rows, and it is what sets its
 * share against a foreground load.  Measured on 12 x 16 GiB local NVMe
 * under four 1 MiB sequential readers, against tuned stock raid6 8+2 on the
 * same disks: 16 rows 0.77x stock's rebuild at 2.6x its foreground, 32 rows
 * 0.99-1.06x at 2.2-2.8x.  32 is also what the default stripe cache holds
 * (1024 / 32 heads a row at a 128 KiB chunk).  The workers sleep on I/O;
 * the count is a queue depth, not a CPU budget.
 */
#define RK_DCL_ROW_REBUILD_WORKERS 32
/* ceiling on one pass's rebuild buffers: nwk x (k + 1) chunks */
#define RK_ROW_RB_BUDGET	(64UL << 20)
/*
 * How far the engine may rebuild ahead of md's cursor, in chunks: the default
 * for sysfs rk_row_rebuild_window, 8 MiB at a 128 KiB chunk.  It bounds work
 * that an interrupted pass throws away and the burst md's throttle lets
 * through, not memory -- a chunk holds buffers only while a worker has it, so
 * what is in flight stays at the worker count whatever the window.  0 selects
 * the synchronous bands above.
 */
#define RK_ROW_REBUILD_WINDOW	64
#define RK_ROW_REBUILD_WINDOW_MAX 1024

/* the window a pass runs with, in chunks; 0 = synchronous bands */
static inline unsigned int raidkm_row_win_size(struct r5conf *conf)
{
	return clamp_t(int, READ_ONCE(conf->row_rb_window), 0,
		       RK_ROW_REBUILD_WINDOW_MAX);
}
/* how often a window worker tries a row it found busy before leaving the
 * chunk to md's cursor, and how long it stands back in between (usec) */
#define RK_ROW_WIN_BUSY_TRIES	8
#define RK_ROW_WIN_BUSY_USEC	250

struct raidkm_row_rb_band {
	struct mddev		*mddev;
	struct md_rdev		*target;
	int			target_slot;
	/* declustered population: the target is per ROW (this row's spare
	 * column), so the band carries the populating disk instead and the
	 * writer resolves the rest -- see raidkm_dcl_rebuild_chunk() */
	bool			dcl;
	int			dcl_X;
	sector_t		start;
	unsigned int		nrows;
	atomic_t		next;
	atomic_t		first_bad;	/* lowest declined row, or nrows */
	u8			*ok;
};

struct raidkm_row_rb_worker {
	struct work_struct		work;
	struct raidkm_row_rb_band	*band;	/* a synchronous band, or ... */
	struct raidkm_row_rb_set	*set;	/* ... the look-ahead window */
	struct raidkm_row_rb_ctx	ctx;
};

static void raidkm_row_rebuild_worker(struct work_struct *work)
{
	struct raidkm_row_rb_worker *w =
		container_of(work, struct raidkm_row_rb_worker, work);
	struct raidkm_row_rb_band *b = w->band;
	struct r5conf *conf = b->mddev->private;
	unsigned int i;

	/* rows past a declined one cannot be claimed this band (progress is a
	 * prefix), so stop taking them: they would be rebuilt again */
	while ((i = (unsigned int)atomic_fetch_inc(&b->next)) < b->nrows &&
	       i < (unsigned int)atomic_read(&b->first_bad)) {
		sector_t sect = b->start + (sector_t)i * conf->chunk_sectors;
		int fb, ret;

		ret = b->dcl ?
			raidkm_dcl_rebuild_chunk(b->mddev, sect, b->dcl_X,
						 &w->ctx) :
			raidkm_row_rebuild_chunk(b->mddev, sect, b->target,
						 b->target_slot, &w->ctx);
		if (ret > 0) {
			b->ok[i] = 1;
			continue;
		}
		if (ret == -EBUSY)
			atomic64_inc(&conf->row_rebuild_declined);
		fb = atomic_read(&b->first_bad);
		while ((int)i < fb && !atomic_try_cmpxchg(&b->first_bad, &fb, i))
			;
	}
}

/* what a window slot says about its chunk; 0 = not rebuilt (yet) */
#define RK_WIN_DONE	1	/* on the member, md may claim it */
#define RK_WIN_BAD	2	/* declined: the stripe cache takes it */
#define RK_WIN_BAD_HARD	3	/* ... a resync/check row, and not because it
				 * was busy (an I/O error, a CRC that
				 * disagrees, a member not plainly healthy):
				 * trying it again at md's cursor would only
				 * read all k + m chunks again */

/* chunk buffers a worker of a set needs: k survivors and the output, or for
 * a resync/check k data, m parity as read and m as computed */
static inline int rk_row_set_nbuf(int k, int sync_m)
{
	return sync_m ? k + 2 * sync_m : k + 1;
}

struct raidkm_row_rb_set {
	int				k;
	int				sync_m;	/* a resync, check or repair of a
						 * healthy array, not a rebuild: its
						 * rows have this many parities, there
						 * is no target, and
						 * raidkm_row_sync_chunk() does the
						 * chunk.  0 = a rebuild */
	int				nbuf;	/* buffers a worker has: k + 1,
						 * or k + 2m for a resync/check */
	unsigned int			chunk_sectors;
	unsigned int			nwk;
	struct raidkm_row_rb_worker	*wk;
	struct raidkm_row_buf		*bufs;	/* nwk x nbuf */

	/*
	 * The look-ahead window (raidkm_row_rebuild_window).  Everything but
	 * next, limit, stop and st[] belongs to md's sync thread, and those
	 * four are all the workers share with it.  Chunk numbers, not sectors.
	 */
	bool				active;
	bool				stop;	/* drain: take no more chunks */
	struct mddev			*mddev;
	struct md_rdev			*target;
	int				target_slot;
	/* declustered population: the disk being populated, or -1 for a
	 * classic rebuild onto target (raidkm_dcl_populate_request) */
	int				dcl_X;
	u32				*mm;	/* ring like st[]: the mismatches a
						 * CHECK found in a done chunk, for
						 * md's cursor to count */
	unsigned int			win;	/* slots in use of st[] */
	s64				head;	/* md's cursor: first unclaimed */
	atomic64_t			next;	/* first chunk no worker has */
	atomic64_t			limit;	/* workers stop short of this */
	atomic64_t			retry;	/* a declined head to try again,
						 * or -1 */
	atomic_t			running; /* workers inside their loop */
	u8				*st;	/* ring, chunk % win */
	wait_queue_head_t		wq;	/* the sync thread, on the head */
};

static inline unsigned int rk_win_slot(const struct raidkm_row_rb_set *set,
				       s64 chunk)
{
	u32 slot;

	div_u64_rem((u64)chunk, set->win, &slot);
	return slot;
}

/*
 * Stop the look-ahead window and wait for its workers.  Whatever it rebuilt
 * beyond md's cursor is simply rebuilt again: those chunks sit above the
 * member's recovery_offset, which trails what raid5_sync_request() returned,
 * and they are counted as unclaimed.  md's sync thread, or conf teardown.
 */
static void raidkm_row_win_drain(struct r5conf *conf,
				 struct raidkm_row_rb_set *set)
{
	unsigned int i, lost = 0;
	s64 c, next;

	if (!set || !set->active)
		return;
	WRITE_ONCE(set->stop, true);
	for (i = 0; i < set->nwk; i++)
		cancel_work_sync(&set->wk[i].work);
	next = atomic64_read(&set->next);
	for (c = set->head; c < next; c++)
		lost += smp_load_acquire(&set->st[rk_win_slot(set, c)]) ==
			RK_WIN_DONE;
	if (lost)
		atomic64_add(lost, &conf->row_rebuild_unclaimed);
	memset(set->st, 0, RK_ROW_REBUILD_WINDOW_MAX);
	atomic64_set(&set->retry, -1);
	set->active = false;
	WRITE_ONCE(set->stop, false);
}

/* drop the pass's rebuild buffers; md's sync thread, or conf teardown */
static void raidkm_row_rb_set_put(struct raidkm_row_rb_set *set)
{
	unsigned int i;

	if (!set)
		return;
	if (set->bufs)
		for (i = 0; i < set->nwk * set->nbuf; i++)
			raidkm_row_buf_free(&set->bufs[i]);
	if (set->wk)
		for (i = 0; i < set->nwk; i++) {
			kfree(set->wk[i].ctx.shs);
			kfree(set->wk[i].ctx.rr);
			kfree(set->wk[i].ctx.sm);
			kfree(set->wk[i].ctx.src);
		}
	kfree(set->mm);
	kfree(set->st);
	kfree(set->bufs);
	kfree(set->wk);
	kfree(set);
}

static void raidkm_row_rb_set_free(struct r5conf *conf)
{
	struct raidkm_row_rb_set *set = conf->row_rb;

	/* its workers use these buffers until the window is drained */
	raidkm_row_win_drain(conf, set);
	/* row_rb_nwk / row_rb_page_bufs keep describing the last set built,
	 * so the shape of a finished pass can still be read */
	conf->row_rb_retry = 0;
	conf->row_rb = NULL;
	raidkm_row_rb_set_put(set);
}

/*
 * The rebuild buffers for this recovery pass, built on its first band and
 * reused by every band after it.  Allocating them per band — 36 chunk-sized
 * folios every 16 rows at 8+2, with no reclaim — failed under a heavy
 * degraded-read load that churns folios of the same order, and each failure
 * sent a whole chunk to the 4 KiB stripe path.  NULL: no set right now
 * (counted by the caller); a failed build is retried a second later.
 * Only md's sync thread calls this, one band at a time.
 */
static struct raidkm_row_rb_set *raidkm_row_rb_set_alloc(struct r5conf *conf,
							 int k, int sync_m,
							 unsigned int nwk,
							 int *page_bufs_out)
{
	int nbuf = rk_row_set_nbuf(k, sync_m);
	unsigned int len = conf->chunk_sectors << 9;
	unsigned int nsh = conf->chunk_sectors / RAID5_STRIPE_SECTORS(conf);
	struct raidkm_row_rb_set *set;
	unsigned int i, j, page_bufs = 0;

	set = kzalloc(sizeof(*set), GFP_NOIO);
	if (!set)
		return NULL;
	set->k = k;
	set->sync_m = sync_m;
	set->nbuf = nbuf;
	set->chunk_sectors = conf->chunk_sectors;
	set->nwk = nwk;
	set->wk = kcalloc(nwk, sizeof(*set->wk), GFP_NOIO);
	set->bufs = kcalloc(nwk * nbuf, sizeof(*set->bufs), GFP_NOIO);
	set->st = kzalloc(RK_ROW_REBUILD_WINDOW_MAX, GFP_NOIO);
	set->mm = kcalloc(RK_ROW_REBUILD_WINDOW_MAX, sizeof(*set->mm),
			  GFP_NOIO);
	if (!set->wk || !set->bufs || !set->st || !set->mm)
		goto fail;
	init_waitqueue_head(&set->wq);
	for (i = 0; i < nwk; i++) {
		struct raidkm_row_rb_ctx *c = &set->wk[i].ctx;

		c->shs = kcalloc(nsh, sizeof(*c->shs), GFP_NOIO);
		c->rr = kzalloc(struct_size(c->rr, src, k), GFP_NOIO);
		if (!c->shs || !c->rr)
			goto fail;
		c->rr->k = k;
		/* a resync/check set: its rows have k + m members */
		if (sync_m) {
			unsigned int nm = k + sync_m;

			c->sm = kcalloc(nm, sizeof(*c->sm), GFP_NOIO);
			c->src = kcalloc(nm, sizeof(*c->src), GFP_NOIO);
			if (!c->sm || !c->src)
				goto fail;
		}
		c->buf = &set->bufs[i * nbuf];
		for (j = 0; j < (unsigned int)nbuf; j++) {
			if (raidkm_row_buf_alloc(&c->buf[j], len))
				goto fail;
			if (!c->buf[j].folio)
				page_bufs++;
		}
		for (j = 0; j < (unsigned int)k; j++)
			c->rr->src[j].addr = c->buf[j].addr;
		c->rr->out_addr = c->buf[k].addr;
	}
	*page_bufs_out = page_bufs;
	return set;

fail:
	raidkm_row_rb_set_put(set);
	return NULL;
}

static struct raidkm_row_rb_set *raidkm_row_rb_set_get(struct r5conf *conf,
							 int k, int sync_m,
							 int workers)
{
	struct raidkm_row_rb_set *set = conf->row_rb;
	unsigned long per_wk = (unsigned long)rk_row_set_nbuf(k, sync_m) *
			       (conf->chunk_sectors << 9);
	struct raidkm_row_rb_set *nset = NULL;
	unsigned int nwk, try_nwk;
	int page_bufs = 0;
	bool usable;

	/* the budget trims workers, never below one: a wide or large-chunk
	 * array still rebuilds by rows, one row at a time */
	nwk = (unsigned int)clamp_t(unsigned long, RK_ROW_RB_BUDGET / per_wk, 1,
				    clamp_t(int, workers,
					    1, RK_ROW_REBUILD_WORKERS_MAX));
	/*
	 * A row in flight holds every stripe head of its chunk (32 at a 128 KiB
	 * chunk), so the workers together can own the whole stripe cache and
	 * at more rows than that every claim past the cache fails, is retried
	 * and ends up declined to the stripe path, which needs stripe heads
	 * too.  So never ask for more than the cache holds -- 8 rows at a 256
	 * cache, which is where the default stood before it became 16 -- and
	 * say what would lift the limit.  (Not less than that: md grows the
	 * cache on demand when writers wait for a stripe head, so a fuller
	 * reserve only costs a read-loaded rebuild rows it could have had.)
	 */
	{
		unsigned int nsh = max_t(unsigned int, 1, conf->chunk_sectors /
					 RAID5_STRIPE_SECTORS(conf));
		unsigned int cache = max(conf->min_nr_stripes,
					 conf->max_nr_stripes);
		unsigned int cap = max_t(unsigned int, 1, cache / nsh);

		/*
		 * A resync or a check runs on a healthy array that is serving
		 * its normal load, and writes need stripe heads of their own:
		 * leave them half the cache.  (The stripe path's sync window
		 * stands back for user I/O in its own way, RAID5_SYNC_HWMARK.)
		 */
		if (sync_m)
			cap = max_t(unsigned int, 1, cap / 2);
		if (nwk > cap) {
			if (!set || set->nwk != cap)
				pr_info_ratelimited("md/raid:%s: row %s limited to %u rows in flight (of %u asked for) by stripe_cache_size=%u; %u would lift it\n",
					mdname(conf->mddev),
					sync_m ? "resync/check" : "rebuild",
					cap, nwk, cache,
					nsh * nwk * (sync_m ? 2 : 1));
			nwk = cap;
		}
	}
	/* a set for this geometry rebuilds rows whatever its worker count */
	usable = set && set->k == k && set->sync_m == sync_m &&
		 set->chunk_sectors == conf->chunk_sectors;
	if (usable && set->nwk == nwk)
		return set;
	if (set && !usable) {
		raidkm_row_rb_set_free(conf);	/* geometry changed */
		set = NULL;
	}
	if (conf->row_rb_retry && time_before(jiffies, conf->row_rb_retry))
		return usable ? set : NULL;
	conf->row_rb_retry = 0;

	/*
	 * Build the new set BEFORE dropping the old one, and settle for fewer
	 * workers rather than none: rk_row_rebuild_workers is live, so a store
	 * during a pass asks for a bigger set (36 MiB of chunk-sized folios at
	 * 32 workers on 8+2/128K) from GFP_NOIO with no reclaim.  Freeing
	 * first and failing would hand the rest of the pass to the 4 KiB
	 * stripe path -- the very fallback the row engine exists to avoid.
	 */
	for (try_nwk = nwk; try_nwk >= 1; try_nwk /= 2) {
		nset = raidkm_row_rb_set_alloc(conf, k, sync_m, try_nwk,
					       &page_bufs);
		if (nset)
			break;
	}
	if (!nset) {
		/* a shortage now need not last: the stripe cache rebuilds what
		 * comes in the meantime, and the set is built again a second
		 * later.  An old set that still fits the geometry keeps
		 * working in the meantime. */
		conf->row_rb_retry = (jiffies + HZ) ?: 1;
		pr_info_ratelimited("md/raid:%s: row rebuild: no buffers, %s for now, retrying\n",
				    mdname(conf->mddev),
				    usable ? "keeping the current workers" :
					     "stripe cache");
		return usable ? set : NULL;
	}
	if (try_nwk != nwk)
		pr_info_ratelimited("md/raid:%s: row rebuild: %u workers, not %u: no buffers for more\n",
				    mdname(conf->mddev), try_nwk, nwk);
	raidkm_row_rb_set_free(conf);	/* drops the old set, clears the retry */
	conf->row_rb = nset;
	WRITE_ONCE(conf->row_rb_nwk, nset->nwk);
	WRITE_ONCE(conf->row_rb_page_bufs, page_bufs);
	conf->row_rb_pace_due = jiffies;
	conf->row_rb_pace_fg = conf->mddev->gendisk ?
		part_stat_read_accum(conf->mddev->gendisk->part0, sectors) : 0;
	return nset;
}

/* rebuild a band; returns the sectors of progress to claim (0 = none) */
static sector_t raidkm_row_rebuild_band(struct mddev *mddev, sector_t sector_nr,
					sector_t max_sector,
					struct md_rdev *target, int target_slot)
{
	struct r5conf *conf = mddev->private;
	struct raidkm_row_rb_band band;
	struct raidkm_row_rb_set *set;
	sector_t avail = max_sector - sector_nr;
	int k = conf->raid_disks - conf->m;
	unsigned int nrows, i, done = 0, unclaimed = 0, nwk;
	u8 ok[RK_ROW_REBUILD_BAND_MAX] = {};

	if (avail < conf->chunk_sectors)
		return 0;
	set = raidkm_row_rb_set_get(conf, k, 0,
				    READ_ONCE(conf->row_rb_workers));
	if (!set) {
		atomic64_inc(&conf->row_rebuild_band_nomem);
		return 0;
	}
	/*
	 * Two rows per worker, so raising rk_row_rebuild_workers raises the
	 * rows actually in flight rather than just the queue behind them, and
	 * every worker still has a spare row to steal when one finishes
	 * early.  The floor keeps the band a sync step's worth of work on
	 * arrays whose worker count the buffer budget trims to one or two (a
	 * wide array, or a large chunk): those used to get 16 rows a step and
	 * would otherwise now pay 8x the sync_request round trips.  At the
	 * default 8 workers this is the 16-row band the engine has always
	 * used.
	 */
	nrows = (unsigned int)min3((sector_t)max_t(unsigned int,
						   RK_ROW_REBUILD_BAND_MIN,
						   set->nwk * RK_ROW_REBUILD_BAND_PER_WK),
				   (sector_t)RK_ROW_REBUILD_BAND_MAX,
				   avail / conf->chunk_sectors);
	if (!nrows)
		return 0;
	nwk = min_t(unsigned int, set->nwk, nrows);

	band.mddev = mddev;
	band.target = target;
	band.target_slot = target_slot;
	band.dcl = false;		/* a stack band: say so explicitly */
	band.dcl_X = -1;
	band.start = sector_nr;
	band.nrows = nrows;
	band.ok = ok;
	atomic_set(&band.next, 0);
	atomic_set(&band.first_bad, nrows);

	for (i = 0; i < nwk; i++) {
		set->wk[i].band = &band;
		INIT_WORK(&set->wk[i].work, raidkm_row_rebuild_worker);
		queue_work(raidkm_row_wq, &set->wk[i].work);
	}
	for (i = 0; i < nwk; i++)
		flush_work(&set->wk[i].work);

	while (done < nrows && ok[done])
		done++;
	for (i = done; i < nrows; i++)
		unclaimed += ok[i];
	atomic64_add(done, &conf->row_rebuild_done);
	if (unclaimed)
		atomic64_add(unclaimed, &conf->row_rebuild_unclaimed);
	return (sector_t)done * conf->chunk_sectors;
}

/* the population window's backpressure gate, defined with the rest of the
 * population pass further down */
static bool raidkm_dcl_pop_admit(struct r5conf *conf, sector_t first,
				 sector_t last);

/*
 * The same band, driving a DECLUSTERED population: rows are handed to the
 * workers, each resolves its own target (this row's spare column) and writes
 * it whole, and the sync step claims the finished PREFIX.  Without this the
 * population would run one row at a time on md's sync thread -- measured on
 * real NVMe (12 x 4 GiB, 8+2 over 12 with 2 spare columns, chunk 128K):
 * 128 KiB writes but 59 MiB/s, against the stripe path's 6.2 KiB at 466.
 * The writes are the point; the spindles are what the band puts back.
 *
 * Returns sectors claimed, all of which the caller must feed to the prefix
 * mark; 0 means the stripe path should take this address.
 */
static sector_t raidkm_dcl_rebuild_band(struct mddev *mddev, sector_t sector_nr,
					sector_t max_sector, int X)
{
	struct r5conf *conf = mddev->private;
	struct dcl_geom *ge = conf->dcl;
	struct raidkm_row_rb_band band;
	struct raidkm_row_rb_set *set;
	sector_t avail = max_sector - sector_nr;
	unsigned int nrows, i, done = 0, unclaimed = 0, nwk;
	u8 ok[RK_ROW_REBUILD_BAND_MAX] = {};

	if (avail < conf->chunk_sectors)
		return 0;
	set = raidkm_row_rb_set_get(conf, (int)ge->k, 0,
				    READ_ONCE(conf->dcl_row_rb_workers));
	if (!set) {
		atomic64_inc(&conf->row_rebuild_band_nomem);
		return 0;
	}
	nrows = (unsigned int)min3((sector_t)max_t(unsigned int,
						   RK_ROW_REBUILD_BAND_MIN,
						   set->nwk * RK_ROW_REBUILD_BAND_PER_WK),
				   (sector_t)RK_ROW_REBUILD_BAND_MAX,
				   avail / conf->chunk_sectors);
	if (!nrows)
		return 0;
	nwk = min_t(unsigned int, set->nwk, nrows);

	band.mddev = mddev;
	band.target = NULL;
	band.target_slot = -1;
	band.dcl = true;
	band.dcl_X = X;
	band.start = sector_nr;
	band.nrows = nrows;
	band.ok = ok;
	atomic_set(&band.next, 0);
	atomic_set(&band.first_bad, nrows);

	/*
	 * Backpressure: the band's whole range at once, exactly as the
	 * content-free branch admits a row's granules as a range.  A band
	 * starts at md's cursor, which is the mark, so pop_room() admits it
	 * whatever the window is (firstg <= base) -- the window bounds what
	 * is UNFINISHED below an address, and a band finishes before it
	 * reports.
	 */
	if (!raidkm_dcl_pop_admit(conf, sector_nr,
				  sector_nr + (sector_t)nrows *
				  conf->chunk_sectors - 1))
		return 0;

	for (i = 0; i < nwk; i++) {
		set->wk[i].band = &band;
		INIT_WORK(&set->wk[i].work, raidkm_row_rebuild_worker);
		queue_work(raidkm_row_wq, &set->wk[i].work);
	}
	for (i = 0; i < nwk; i++)
		flush_work(&set->wk[i].work);

	while (done < nrows && ok[done])
		done++;
	for (i = done; i < nrows; i++)
		unclaimed += ok[i];
	if (unclaimed)		/* rebuilt past a declined row: redone later */
		atomic64_add(unclaimed, &conf->row_rebuild_unclaimed);
	return (sector_t)done * conf->chunk_sectors;
}

/*
 * The look-ahead window: the engine owns the pass (rk_row_rebuild_window).
 *
 * A band is synchronous -- md's sync thread hands out its rows, waits for the
 * slowest, reports the prefix and only then asks for the next band, so the
 * workers stand idle for every round trip through md_do_sync() and whatever
 * a band rebuilt past a declined row is thrown away.  Here the workers keep
 * going instead: they take chunks in order up to `limit`, a window ahead of
 * md's cursor, and raid5_sync_request() returns the contiguous finished prefix
 * at the cursor, waiting for the head chunk only.
 *
 *   - md's cursor still moves in whole chunks and never past one that is not
 *     on the member, so recovery_offset trails the prefix and what the window
 *     holds beyond it can be lost at any time: an interrupted pass drains it
 *     (the final raid5_sync_request() call) and rebuilds those chunks again.
 *     Until md reaches them they stay right the way a band's early rows do:
 *     a write to the row goes to the member under recovery at every offset
 *     (ops_run_io() tests only Faulty), and the row claim keeps such a write
 *     out of the chunk while it is being rebuilt.
 *   - md's throttle keeps working by backpressure: when md sleeps the window
 *     fills and the workers stop, a window's worth past the rate asked for.
 *   - A declined chunk no longer ends anything.  When md's cursor reaches it
 *     the stripe cache rebuilds that one chunk (the sync window below stops
 *     at the chunk boundary) while the workers carry on beyond it, and the
 *     chunks they finished meanwhile are claimed, not rebuilt twice.
 *
 * The sync thread never sends a chunk to the stripe cache that a worker has
 * or may yet take: it waits out a head in flight, and takes an undispatched
 * head away from the workers (`next`) before giving it up.  A sync request on
 * a stripe a worker has claimed is a combination a band never produced.
 */
static void raidkm_row_rebuild_win_worker(struct work_struct *work)
{
	struct raidkm_row_rb_worker *w =
		container_of(work, struct raidkm_row_rb_worker, work);
	struct raidkm_row_rb_set *set = w->set;
	struct mddev *mddev = set->mddev;
	struct r5conf *conf = mddev->private;

	atomic_inc(&set->running);
	for (;;) {
		s64 c = atomic64_read(&set->next);
		int ok, tries;

		/* a quiesce waits for our stripes; an interrupted pass, or a
		 * window being drained, would only throw the chunk away */
		if (READ_ONCE(set->stop) || READ_ONCE(conf->quiesce) ||
		    test_bit(MD_RECOVERY_INTR, &mddev->recovery))
			break;
		/* the head md is waiting on comes before anything new */
		if (atomic64_read(&set->retry) >= 0)
			c = atomic64_xchg(&set->retry, -1);
		else
			c = -1;
		if (c < 0) {
			c = atomic64_read(&set->next);
			if (c >= atomic64_read(&set->limit)) {
				/*
				 * The window is full: go home -- but say so
				 * FIRST and look again, because md's sync
				 * thread raises `limit` (or posts a `retry`)
				 * and THEN reads `running` to decide whether
				 * anyone needs waking (raidkm_row_win_kick).
				 * One of us always sees the other's store;
				 * without the second look a worker could leave
				 * just as room appeared, unseen, and the head
				 * would sit until the wait's timeout -- 50 ms,
				 * a quarter of a short pass on a fast rig.
				 */
				atomic_dec(&set->running);
				smp_mb__after_atomic();	/* pairs with the kick's */
				if (READ_ONCE(set->stop) ||
				    (atomic64_read(&set->next) >=
				     atomic64_read(&set->limit) &&
				     atomic64_read(&set->retry) < 0))
					return;
				atomic_inc(&set->running);
				continue;
			}
			if (!atomic64_try_cmpxchg(&set->next, &c, c + 1))
				continue;
		}
		/*
		 * A busy row costs nothing to decline, and that is the
		 * trouble: when stripes run short for a moment every worker
		 * that meets one moves straight on to the next chunk and
		 * declines that too, a run of chunks is written off within
		 * microseconds, and md's cursor then has them redone one at a
		 * time.  The bands never did this -- a declined row ended the
		 * band, everyone stood back, and the next band took the row
		 * again at full width.  (8+2 NVMe, 16 workers under a
		 * sequential read: 287 MiB/s against the bands' 312 before
		 * this, with 270-590 chunks a pass redone at the head.)  So
		 * the worker that met the row stands back itself, briefly,
		 * while the others carry on.
		 */
		for (tries = 0; ; tries++) {
			sector_t sect = (sector_t)c * conf->chunk_sectors;
			u32 mism = 0;

			/* RK_DCL_ROW_EMPTY (no chain crosses X here) is > 0:
			 * nothing to write, and md may claim it all the same */
			if (set->sync_m)
				ok = raidkm_row_sync_chunk(mddev, sect, &w->ctx,
							   &mism);
			else
				ok = set->dcl_X >= 0 ?
					raidkm_dcl_rebuild_chunk(mddev, sect,
								 set->dcl_X,
								 &w->ctx) :
					raidkm_row_rebuild_chunk(mddev, sect,
						set->target, set->target_slot,
						&w->ctx);
			/* before the release below, which publishes it */
			if (set->sync_m && ok > 0)
				set->mm[rk_win_slot(set, c)] = mism;
			if (ok != -EBUSY)
				break;
			if (tries >= RK_ROW_WIN_BUSY_TRIES ||
			    READ_ONCE(set->stop) || READ_ONCE(conf->quiesce) ||
			    test_bit(MD_RECOVERY_INTR, &mddev->recovery)) {
				atomic64_inc(set->sync_m ?
					     &conf->row_sync_declined :
					     &conf->row_rebuild_declined);
				break;
			}
			atomic64_inc(&conf->row_rebuild_retries);
			usleep_range(RK_ROW_WIN_BUSY_USEC,
				     2 * RK_ROW_WIN_BUSY_USEC);
		}
		/*
		 * Release: md's sync thread reports this chunk as rebuilt on
		 * the strength of this store, and everything the chunk did --
		 * the member write, the published CRCs, the stripes released
		 * -- has to be visible to it first.
		 */
		smp_store_release(&set->st[rk_win_slot(set, c)],
				  ok > 0 ? RK_WIN_DONE :
				  ok == 0 && set->sync_m ? RK_WIN_BAD_HARD :
							   RK_WIN_BAD);
		wake_up(&set->wq);
	}
	atomic_dec(&set->running);
}

/*
 * Wake the workers that went home when the window filled.  One that is still
 * in its loop reads `limit` and `retry` for itself before every chunk, so
 * while all of them are -- the steady state whenever the member is the limit,
 * which is where a sync step returns a chunk or two at a time -- there is
 * nothing to queue, and md's sync thread does not pay for nwk queue_work()
 * calls per step.  Callers store `limit` or `retry` BEFORE calling this, and
 * a worker announces that it is leaving before it looks at them a last time
 * (raidkm_row_rebuild_win_worker), so a worker on its way out is never
 * missed.  (A worker sent home by a quiesce or an interrupt leaves without
 * that handshake; the head wait's timeout is for those.)
 */
static void raidkm_row_win_kick(struct raidkm_row_rb_set *set)
{
	unsigned int i;

	smp_mb();	/* our caller's store, then `running`: see the worker */
	if (atomic_read(&set->running) >= (int)set->nwk)
		return;
	if (atomic64_read(&set->retry) < 0 &&
	    atomic64_read(&set->next) >= atomic64_read(&set->limit))
		return;
	for (i = 0; i < set->nwk; i++)
		queue_work(raidkm_row_wq, &set->wk[i].work);
}

/* rebuild through the window; returns the sectors of progress to claim
 * (0 = the chunk at sector_nr goes to the stripe cache).  @sync_m: not a
 * rebuild but a resync, check or repair of a healthy array with that many
 * parities (no target; raidkm_row_sync_chunk), or 0. */
static sector_t raidkm_row_rebuild_window(struct mddev *mddev,
					  sector_t sector_nr,
					  sector_t max_sector,
					  struct md_rdev *target,
					  int target_slot, int dcl_X, int k,
					  int sync_m, unsigned int win)
{
	struct r5conf *conf = mddev->private;
	struct raidkm_row_rb_set *set = conf->row_rb;
	sector_t tmp;
	s64 head, end_c;
	unsigned int i, n = 0, slot;
	bool retried = false;
	ktime_t t0;
	u8 st;

	tmp = sector_nr;
	sector_div(tmp, conf->chunk_sectors);
	head = (s64)tmp;
	/* sync_max bounds what may be rebuilt, not just what is reported */
	tmp = min(max_sector, READ_ONCE(mddev->resync_max));
	sector_div(tmp, conf->chunk_sectors);
	end_c = (s64)tmp;
	if (head >= end_c) {
		/*
		 * md may not reach this chunk after all -- sync_max can be
		 * lowered under a running pass, and md_do_sync() tested it
		 * before calling in.  The stripe cache takes the chunk from
		 * here, so the window must not be left holding it: that is the
		 * one combination this engine promises never to produce.
		 */
		raidkm_row_win_drain(conf, conf->row_rb);
		return 0;
	}

	/*
	 * md's cursor is the authority.  It leaves the window when a bitmap
	 * skips ahead or a pass restarts; the member or the knob can change
	 * under a pass as well.  All rare, and all answered the same way.
	 */
	if (set && set->active &&
	    (set->head != head || set->target != target ||
	     set->target_slot != target_slot || set->dcl_X != dcl_X ||
	     set->sync_m != sync_m || set->win != win))
		raidkm_row_win_drain(conf, set);
	/* a changed geometry or worker count builds a new set, which drains
	 * the old one on its way out (raidkm_row_rb_set_free) */
	set = raidkm_row_rb_set_get(conf, k, sync_m,
				    dcl_X >= 0 ?
				    READ_ONCE(conf->dcl_row_rb_workers) :
				    READ_ONCE(conf->row_rb_workers));
	if (!set) {
		atomic64_inc(&conf->row_rebuild_band_nomem);
		return 0;
	}
	if (!set->active) {
		set->mddev = mddev;
		set->target = target;
		set->target_slot = target_slot;
		set->dcl_X = dcl_X;
		set->win = win;
		set->head = head;
		atomic64_set(&set->next, head);
		atomic64_set(&set->retry, -1);
		atomic_set(&set->running, 0);
		for (i = 0; i < set->nwk; i++) {
			set->wk[i].set = set;
			INIT_WORK(&set->wk[i].work,
				  raidkm_row_rebuild_win_worker);
		}
		set->active = true;
	}
	atomic64_set(&set->limit, min_t(s64, head + win, end_c));
	raidkm_row_win_kick(set);

	slot = rk_win_slot(set, head);
	t0 = ktime_get();
again:
	while (!(st = smp_load_acquire(&set->st[slot]))) {
		s64 nx = head;

		/*
		 * Nobody has the head and, quiesced or interrupted, nobody is
		 * going to take it: keep it from the workers for good -- out
		 * of `next`, or back out of `retry` -- and let the stripe
		 * cache have it, which knows how to wait out a quiesce and is
		 * where md looks for an interrupt.  A head that IS in flight
		 * is waited for -- one chunk's I/O.
		 */
		if ((READ_ONCE(conf->quiesce) ||
		     test_bit(MD_RECOVERY_INTR, &mddev->recovery)) &&
		    (atomic64_try_cmpxchg(&set->next, &nx, head + 1) ||
		     atomic64_cmpxchg(&set->retry, head, -1) == head)) {
			st = RK_WIN_BAD;
			break;
		}
		/* the timeout re-kicks workers a passing quiesce sent home */
		if (!wait_event_timeout(set->wq,
					smp_load_acquire(&set->st[slot]),
					HZ / 20))
			atomic64_inc(&conf->row_rebuild_head_timeouts);
		raidkm_row_win_kick(set);
	}
	/*
	 * Declined while it was still ahead of md's cursor, which is early:
	 * the row was busy THEN.  Try it once more now that md is here, which
	 * is the chance a band gave every declined row by starting the next
	 * band on it.  Most of what declines under a read load passes this
	 * time, and only what declines twice costs 32 stripe heads.
	 */
	if (st == RK_WIN_BAD && !retried && !READ_ONCE(conf->quiesce) &&
	    !test_bit(MD_RECOVERY_INTR, &mddev->recovery)) {
		retried = true;
		atomic64_inc(&conf->row_rebuild_retries);
		WRITE_ONCE(set->st[slot], 0);
		/* the clear, THEN the post -- see the barrier below */
		smp_wmb();
		atomic64_set(&set->retry, head);
		raidkm_row_win_kick(set);
		goto again;
	}
	atomic64_add(ktime_to_ns(ktime_sub(ktime_get(), t0)),
		     &conf->row_rebuild_head_wait_ns);

	if (st == RK_WIN_DONE)
		while (head + n < atomic64_read(&set->limit) &&
		       smp_load_acquire(&set->st[rk_win_slot(set, head + n)]) ==
		       RK_WIN_DONE)
			n++;
	/*
	 * What a check found in the chunks md is about to claim: counted
	 * here, once, and not by the worker, which may have checked a chunk
	 * that a drain then throws away and the pass checks again.  (A repair
	 * or a resync counts where it rewrites, and leaves 0 here.)
	 */
	if (set->sync_m && n) {
		u64 mism = 0;

		for (i = 0; i < n; i++)
			mism += set->mm[rk_win_slot(set, head + i)];
		if (mism) {
			atomic64_add(mism * RAID5_STRIPE_SECTORS(conf),
				     &mddev->resync_mismatches);
			atomic64_add(mism, &conf->row_sync_mismatch_blocks);
		}
	}
	/*
	 * Hand the slots back BEFORE raising the limit: chunk c + win reuses
	 * the slot of chunk c, and a worker may take it the moment the limit
	 * allows.  A declined head is consumed too -- the stripe cache takes
	 * that chunk from here, and md's next call on the chunk grid is the
	 * one after it.
	 */
	for (i = 0; i < max(n, 1U); i++)
		WRITE_ONCE(set->st[rk_win_slot(set, head + i)], 0);
	set->head = head + max(n, 1U);
	/*
	 * ... and the clears have to be VISIBLE before the limit that lets a
	 * worker reuse those slots, not merely written first.  A worker in its
	 * loop reads `limit` itself, with nothing to pair with; if it saw the
	 * new limit while a clear was still in this CPU's store buffer, it
	 * could take chunk head + win, spend a chunk's I/O on it, publish
	 * RK_WIN_DONE for the slot -- and then our clear would land on top and
	 * lose it.  Nothing re-dispatches that chunk (`next` is past it), so
	 * the next sync step would wait on a head no one is coming back for.
	 * Free on x86; the arm64 build is why it is written down.
	 */
	smp_wmb();
	atomic64_set(&set->limit, min_t(s64, set->head + win, end_c));
	raidkm_row_win_kick(set);

	if (!n)
		return 0;
	atomic64_add(n, set->sync_m ? &conf->row_sync_done :
				    &conf->row_rebuild_done);
	return (sector_t)n * conf->chunk_sectors;
}

/*
 * Row layer, full-row write.
 *
 * A write that covers a whole row (k chunks at one member offset: 1 MiB at
 * 8+2 with 128 KiB chunks) already reaches the members as one request per
 * member through the stripe cache, and its parity is already one syndrome call
 * per row.  What it costs there is CPU: 32 stripe heads per row, each taking
 * and dropping its locks for every one of the k data pages added and every
 * member bio issued and completed (on a CPU-bound 8+2 rig, ~37% of the write
 * path's busy CPU was that lock traffic, parity ~15%).  Here the row is written
 * without any of it: parity is computed straight from the caller's pages, and
 * each member gets one bio -- a clone of the caller's bio for a data chunk, a
 * chunk-sized buffer for a parity chunk.
 *
 * Correctness against the stripe cache comes from a row lock
 * (raidkm_row_write_lock): the row's slot in conf->row_wlock is set, every
 * stripe of the row already in the cache must be idle, and those have their
 * cached pages dropped, which the write makes stale.  Until the member writes
 * are done, any stripe-cache access to the row -- read, write, sync, discard --
 * waits in raid5_get_active_stripe().  No stripe head is taken, so the row
 * path does not need room in the stripe cache.  Row readers
 * (degraded read) see the write through the row's write generation, as they
 * see a stripe-cache write.  Nothing waits for the row path: a bio whose
 * rows cannot all be claimed at once, or with no context free, goes to the
 * stripe cache whole (raidkm_row_write_bio).
 *
 * A degraded array keeps the row path: a member that is gone (no rdev, or
 * Faulty) is not written, as ops_run_io() writes nothing to it, and the row
 * is written to the others -- parity comes from the caller's k data chunks,
 * all of which are in the bio whichever member is missing.  Its CRCs are
 * stored all the same, as ops_run_io() stores them before it looks at the
 * rdev: a degraded read verifies the chunk it rebuilds against them.  The
 * write-intent bitmap keeps the row's bits while the array is degraded (md's
 * end_write), so a re-added member is resynced over it.
 *
 * Kept narrow on purpose -- everything else goes to the stripe cache: no
 * recovering or replacement member, no reshape, no sync pass running
 * (raid5_sync_request waits out row writes in flight: see the fence below,
 * which a recovery onto a spare runs into too), skip_copy on (the caller's
 * pages are both the parity source and the data written, which is only safe
 * with the stable pages skip_copy asks the block layer for), and no journal,
 * PPL or declustered layout.  A write-intent bitmap is kept as the stripe
 * path keeps it -- md core counts the caller's bio, the row flushes the bits
 * before its member writes (_submit) and completes behind a pending
 * superblock update (_done) -- and so is a native checksum: the CRC of every
 * block the row writes, data and parity, is stored before any member write
 * goes out, as ops_run_io() stores it at write issue.
 */
struct raidkm_row_wctx;

struct raidkm_row_wmember {
	struct raidkm_row_wctx	*w;
	struct md_rdev		*rdev;		/* NULL = gone, not written */
	int			disk;		/* its slot: native-checksum key */
	int			failed;		/* its write returned an error */
};

struct raidkm_row_wctx {
	struct list_head	list;		/* conf->row_wctx_free while idle */
	struct work_struct	submit;		/* issues the member writes */
	struct work_struct	work;		/* runs when they are done */
	struct r5conf		*conf;
	struct bio		*raid_bio;
	struct raidkm_row_bucket *bucket;
	sector_t		msect;		/* member sector of the row */
	unsigned int		base;		/* bytes into raid_bio: the row */
	blk_opf_t		opf;		/* for the member writes */
	atomic_t		pending;
	/* fixed when built; a context of another geometry is rebuilt */
	int			k, m;
	int			nmissing;	/* members not written: gone */
	int			last;		/* the last member written */
	unsigned int		chunk_sectors;
	atomic64_t		*wslot;		/* the row's lock slot, NULL = not locked */
	u64			row;
	bool			bitmap;		/* counted in the write-intent bitmap */
	struct raidkm_row_buf	*pbuf;		/* m parity chunks */
	unsigned char		**src;		/* k data, then m parity: */
	unsigned char		**dst;		/* = src + k */
	struct bvec_iter	*it;		/* k: each data chunk in the bio */
	u32			*crc;		/* k: native checksum, block so far */
	struct raidkm_row_wmember mw[];		/* k + m, by generator row */
};

static void raidkm_row_write_done(struct work_struct *work);
static void raidkm_row_write_submit(struct work_struct *work);

static void raidkm_row_wctx_free(struct raidkm_row_wctx *w)
{
	int i;

	if (!w)
		return;
	if (w->pbuf)
		for (i = 0; i < w->m; i++)
			raidkm_row_buf_free(&w->pbuf[i]);
	kfree(w->pbuf);
	kfree(w->src);
	kfree(w->it);
	kfree(w->crc);
	kfree(w);
}

static struct raidkm_row_wctx *raidkm_row_wctx_alloc(struct r5conf *conf,
						     int k, int m)
{
	const gfp_t gfp = GFP_NOIO | __GFP_NOWARN;
	unsigned int len = conf->chunk_sectors << 9;
	struct raidkm_row_wctx *w;
	int i;

	w = kzalloc(struct_size(w, mw, k + m), gfp);
	if (!w)
		return NULL;
	w->conf = conf;
	w->k = k;
	w->m = m;
	w->chunk_sectors = conf->chunk_sectors;
	INIT_WORK(&w->submit, raidkm_row_write_submit);
	INIT_WORK(&w->work, raidkm_row_write_done);
	w->pbuf = kcalloc(m, sizeof(*w->pbuf), gfp);
	/* one array, data then parity: raid6's gen_syndrome takes it whole */
	w->src = kcalloc(k + m, sizeof(*w->src), gfp);
	w->it = kcalloc(k, sizeof(*w->it), gfp);
	w->crc = kcalloc(k, sizeof(*w->crc), gfp);
	if (!w->pbuf || !w->src || !w->it || !w->crc)
		goto fail;
	w->dst = w->src + k;
	for (i = 0; i < m; i++)
		if (raidkm_row_buf_alloc(&w->pbuf[i], len))
			goto fail;
	return w;
fail:
	raidkm_row_wctx_free(w);
	return NULL;
}

/* an idle context for a k + m row, or NULL: rk_row_write_depth are in use */
static struct raidkm_row_wctx *raidkm_row_wctx_get(struct r5conf *conf,
						   int k, int m)
{
	struct raidkm_row_wctx *w;

	spin_lock(&conf->row_wctx_lock);
	w = list_first_entry_or_null(&conf->row_wctx_free,
				     struct raidkm_row_wctx, list);
	if (w) {
		list_del(&w->list);
	} else if (conf->row_wctx_nr < READ_ONCE(conf->row_write_depth)) {
		conf->row_wctx_nr++;
	} else {
		spin_unlock(&conf->row_wctx_lock);
		return NULL;
	}
	spin_unlock(&conf->row_wctx_lock);

	if (w && w->k == k && w->m == m &&
	    w->chunk_sectors == conf->chunk_sectors)
		return w;
	/* none idle (a slot was reserved above), or built for a geometry a
	 * reshape has since changed: build one; this happens at most
	 * rk_row_write_depth times per geometry */
	raidkm_row_wctx_free(w);
	w = raidkm_row_wctx_alloc(conf, k, m);
	if (!w) {
		spin_lock(&conf->row_wctx_lock);
		conf->row_wctx_nr--;
		spin_unlock(&conf->row_wctx_lock);
	}
	return w;
}

static void raidkm_row_wctx_put(struct r5conf *conf, struct raidkm_row_wctx *w)
{
	spin_lock(&conf->row_wctx_lock);
	if (!READ_ONCE(conf->row_write) ||
	    conf->row_wctx_nr > READ_ONCE(conf->row_write_depth)) {
		conf->row_wctx_nr--;
		spin_unlock(&conf->row_wctx_lock);
		raidkm_row_wctx_free(w);
		return;
	}
	list_add(&w->list, &conf->row_wctx_free);
	spin_unlock(&conf->row_wctx_lock);
}

/* free the idle contexts; ones in flight are freed as they come back if the
 * knob is off (raidkm_row_wctx_put), and at the latest by free_conf() */
static void raidkm_row_wctx_free_idle(struct r5conf *conf)
{
	struct raidkm_row_wctx *w, *tmp;
	LIST_HEAD(idle);

	spin_lock(&conf->row_wctx_lock);
	list_for_each_entry_safe(w, tmp, &conf->row_wctx_free, list) {
		list_move(&w->list, &idle);
		conf->row_wctx_nr--;
	}
	spin_unlock(&conf->row_wctx_lock);
	list_for_each_entry_safe(w, tmp, &idle, list) {
		list_del(&w->list);
		raidkm_row_wctx_free(w);
	}
}

/*
 * m parity chunks from k data chunks, @len bytes of each: @src holds the k
 * data pointers followed by the m parity pointers (@dst == src + k) -- the
 * stripe path's own encoders, so the two paths cannot disagree.  At m == 2
 * that is raid6's P+Q (async_gen_syndrome's routine), whose Q weights data
 * index d by 2^d; above it, ISA-L with the tables raidkm_build_ec() made for
 * this geometry (conf->ec_g_tbls_*, as isal_gen_syndrome_m uses).  @len is a
 * multiple of the sector size, which covers the widest raid6 unroll.
 */
static void raidkm_row_encode(struct r5conf *conf, unsigned int len, int k,
			      int m, unsigned char **src, unsigned char **dst)
{
	if (m == 2 && k >= 2) {		/* raid6 wants at least 4 disks */
		raid6_call.gen_syndrome(k + 2, len, (void **)src);
		return;
	}
	/* ec_encode_data_*_gfni bracket kernel_fpu themselves */
	if (isal_have_avx512_gfni())
		ec_encode_data_avx512_gfni(len, k, m, conf->ec_g_tbls_gfni,
					   src, dst);
	else if (isal_have_gfni())
		ec_encode_data_avx2_gfni(len, k, m, conf->ec_g_tbls_gfni,
					 src, dst);
	else
		ec_encode_data_base(len, k, m, conf->ec_g_tbls_base, src, dst);
}

/*
 * May @bi go to the row path at all?  A degraded array may: per row, the
 * members decide (raidkm_row_write_prep), and they are the authority on how
 * many are gone.
 */
static bool raidkm_lost_gating(struct r5conf *conf);

/* any listed block in the member rows @bi spans */
static bool raidkm_lost_bio_listed_rows(struct r5conf *conf, struct bio *bi)
{
	unsigned int cs = conf->chunk_sectors;
	int k = conf->raid_disks - conf->m;
	u64 r, r0, r1;

	if (!atomic_long_read(&conf->lost->count))
		return false;
	r0 = div_u64(div_u64(bi->bi_iter.bi_sector, cs), k);
	r1 = div_u64(div_u64(bio_end_sector(bi) - 1, cs), k);
	for (r = r0; r <= r1; r++)
		if (raidkm_lost_row_has(conf, r))
			return true;
	return false;
}

/* any member row @bi spans that may hold a live stash record */
static bool raidkm_stash_bio_live_rows(struct r5conf *conf, struct bio *bi)
{
	unsigned int cs = conf->chunk_sectors;
	int k = conf->raid_disks - conf->m;
	u64 r, r0, r1;

	if (READ_ONCE(conf->stash->pending))
		return true;
	r0 = div_u64(div_u64(bi->bi_iter.bi_sector, cs), k);
	r1 = div_u64(div_u64(bio_end_sector(bi) - 1, cs), k);
	for (r = r0; r <= r1; r++)
		if (raidkm_stash_row_live(conf, r))
			return true;
	return false;
}

static bool raidkm_row_write_ok(struct mddev *mddev, struct r5conf *conf,
				struct bio *bi)
{
	return READ_ONCE(conf->row_write) &&
	       bio_op(bi) == REQ_OP_WRITE &&
	       !(bi->bi_opf & (REQ_PREFLUSH | REQ_NOWAIT)) &&
	       !IS_ENABLED(CONFIG_HIGHMEM) &&	/* parity reads page_address() */
	       conf->skip_copy && !conf->dcl &&
	       !raid5_has_log(conf) && !raid5_has_ppl(conf) &&
	       conf->reshape_progress == MaxSector &&
	       conf->chunk_sectors &&
	       conf->raid_disks <= RAIDKM_MAX_STRIPE_DISKS &&
	       !test_bit(MD_RECOVERY_RUNNING, &mddev->recovery) &&
	       /* lost list: the stripe path clears entries as it writes */
	       (!conf->lost || (!raidkm_lost_gating(conf) &&
				!raidkm_lost_bio_listed_rows(conf, bi))) &&
	       /* stash mode: a row with a live record goes through the stash */
	       (!conf->stash || !raidkm_stash_bio_live_rows(conf, bi));
}

/*
 * The caller's pages for [base, base + bytes) of @bio: every piece a whole
 * number of sectors, so no encode run is shorter than one.
 */
static bool raidkm_row_write_bvecs_ok(struct bio *bio, unsigned int base,
				      unsigned int bytes)
{
	struct bvec_iter it = bio->bi_iter;

	bio_advance_iter(bio, &it, base);
	while (bytes) {
		struct bio_vec bv = mp_bvec_iter_bvec(bio->bi_io_vec, it);
		unsigned int l = min(bv.bv_len, bytes);

		if ((bv.bv_offset | l) & (SECTOR_SIZE - 1))
			return false;
		bio_advance_iter_single(bio, &it, l);
		bytes -= l;
	}
	return true;
}

/*
 * Give the row back to the stripe cache: whoever waits for it in
 * raid5_get_active_stripe() looks again.  A bounced aligned read parked for
 * raid5d (retry_aligned_read asks without blocking) is retried when raid5d
 * next runs, so poke it -- only then.
 */
static void raidkm_row_write_unlock(struct r5conf *conf,
				    struct raidkm_row_wctx *w)
{
	u64 locked = w->row + 1;

	if (!w->wslot)
		return;
	/* a stripe-cache request waits for this row: keep the row for it */
	if (atomic64_cmpxchg(w->wslot, locked, 0) != locked)
		atomic64_set(w->wslot, locked | RAIDKM_ROW_WLOCK_GRACE);
	w->wslot = NULL;
	if (wq_has_sleeper(&conf->row_write_wait))	/* orders the slot */
		wake_up(&conf->row_write_wait);
	if (READ_ONCE(conf->retry_read_aligned) ||
	    READ_ONCE(conf->retry_read_aligned_list))
		md_wakeup_thread(conf->mddev->thread);
}

/*
 * Own the row: set its slot, then walk its stripes under their hash locks.
 * A stripe that is in use means the stripe cache is working on the row:
 * give it up (false).  An idle one keeps its R5_UPTODATE pages as a cache --
 * parity left by a read-modify-write, typically -- which the write is about
 * to make stale: drop them, or the next read-modify-write of that stripe
 * computes its parity from the old parity.  Nothing can take an idle stripe
 * while we hold its hash lock, and after the walk nothing can take one at
 * all until the slot clears (raid5_get_active_stripe).
 */
static bool raidkm_row_write_lock(struct r5conf *conf,
				  struct raidkm_row_wctx *w)
{
	atomic64_t *slot = raidkm_row_wslot(conf, w->row);
	/* now, not when the context was built: stripe_size can change */
	unsigned int nsh = conf->chunk_sectors / RAID5_STRIPE_SECTORS(conf);
	sector_t first = w->msect;
	bool busy = false;
	int j, i;

	if (atomic64_cmpxchg(slot, 0, w->row + 1) != 0)
		return false;		/* this row, or one sharing its slot */
	w->wslot = slot;
	smp_mb__after_atomic();		/* the slot, then the walk */

	for (j = 0; j < nsh && !busy; j++) {
		sector_t sect = first + j * RAID5_STRIPE_SECTORS(conf);
		int h = stripe_hash_locks_hash(conf, sect, 0);
		struct stripe_head *sh;

		spin_lock_irq(conf->hash_locks + h);
		sh = __find_stripe(conf, sect, conf->generation, 0);
		/* in use: referenced, or queued for handling on a list with
		 * a zero count */
		if (sh && (atomic_read(&sh->count) || sh->batch_head ||
			   test_bit(STRIPE_HANDLE, &sh->state) ||
			   test_bit(STRIPE_DELAYED, &sh->state) ||
			   test_bit(STRIPE_BIT_DELAY, &sh->state) ||
			   test_bit(STRIPE_ROW_SYNC, &sh->state)))
			busy = true;
		else if (sh)
			for (i = 0; i < sh->disks; i++)
				clear_bit(R5_UPTODATE, &sh->dev[i].flags);
		spin_unlock_irq(conf->hash_locks + h);
	}
	if (busy)
		raidkm_row_write_unlock(conf, w);
	return !busy;
}

/*
 * A row write is over (or never started): let a sync pass that waits for row
 * writes (raid5_sync_request) or a quiesce (raid5_quiesce) go ahead.  The last
 * thing a row write does with conf -- the quiesce is what lets the array be
 * stopped and conf freed.
 */
static void raidkm_row_write_unfence(struct r5conf *conf)
{
	if (atomic_dec_and_test(&conf->row_writes)) {
		if (wq_has_sleeper(&conf->row_write_wait))
			wake_up(&conf->row_write_wait);
		wake_up(&conf->wait_for_quiescent);
	}
}

static void raidkm_row_write_endio(struct bio *bi)
{
	struct raidkm_row_wmember *mw = bi->bi_private;
	struct raidkm_row_wctx *w = mw->w;

	if (bi->bi_status)
		WRITE_ONCE(mw->failed, 1);
	bio_put(bi);
	if (atomic_dec_and_test(&w->pending))
		queue_work(raidkm_row_wq, &w->work);
}

/*
 * Every member write of the row is done.  In process context: the release
 * takes stripe_lock with spin_lock_irq, and a failed member may be given a
 * bad block or failed (both can sleep).
 */
static void raidkm_row_write_done(struct work_struct *work)
{
	struct raidkm_row_wctx *w = container_of(work, struct raidkm_row_wctx,
						 work);
	struct r5conf *conf = w->conf;
	struct mddev *mddev = conf->mddev;
	struct bio *raid_bio = w->raid_bio;
	int i, nfail = 0;

	for (i = 0; i < w->k + w->m; i++) {
		struct md_rdev *rdev = w->mw[i].rdev;

		if (!rdev)
			continue;	/* gone: not written */
		if (READ_ONCE(w->mw[i].failed)) {
			/*
			 * What raid5_end_write_request() and handle_stripe()
			 * do for a stripe: remember the error, ask for a
			 * replacement, and record the chunk as a bad block on
			 * the member -- or, if it cannot take one, fail it.
			 * Either way the row then reads back through parity.
			 */
			nfail++;
			atomic64_inc(&conf->row_write_errors);
			set_bit(WriteErrorSeen, &rdev->flags);
			if (!test_and_set_bit(WantReplacement, &rdev->flags))
				set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
			if (!rk_set_badblocks(rdev, w->msect,
						w->chunk_sectors, 0))
				md_error(mddev, rdev);
		}
		rdev_dec_pending(rdev, mddev);
		w->mw[i].rdev = NULL;
	}
	/* the members hold the new row: row readers may use it again ... */
	atomic_dec(&w->bucket->inflight);
	/* ... and the stripe cache may have it back */
	raidkm_row_write_unlock(conf, w);
	if (nfail + w->nmissing > w->m)
		raid_bio->bi_status = BLK_STS_IOERR;	/* beyond the parity */
	/*
	 * A failed member is now a bad block or a failed disk -- in memory.
	 * As the stripe path holds a stripe's bios while MD_SB_CHANGE_PENDING
	 * is set, the caller's write is not acknowledged before that is on
	 * disk: after a crash the member must not come back looking in sync
	 * with the old contents of a chunk the caller was told is written.
	 *
	 * With a bitmap every row waits, not only a failed one, and before
	 * the bitmap is told -- below, or by md core when the caller's bio
	 * completes (md_end_clone_io) after the bio_endio: md's end_write
	 * moves events_cleared up to mddev->events whenever the array is not
	 * degraded, and a member whose superblock write is failing still
	 * counts as in sync until super_written() fails it.  A clear in that
	 * window leaves the member behind events_cleared, and its re-add is
	 * refused for good -- a full rebuild.  handle_stripe() keeps a
	 * stripe's clean-up behind the same flag.
	 *
	 * So does a row that left out a gone member, bitmap or not: the member
	 * may have failed a moment ago (md_error sets MD_SB_CHANGE_PENDING),
	 * and until the superblock says so it would come back from a crash in
	 * sync, holding the old chunk.  The stripe path holds the stripe while
	 * the flag is set; once the member's loss is on disk the wait is free.
	 */
	if (nfail)
		md_wakeup_thread(mddev->thread);
	if (nfail || w->nmissing || w->bitmap)
		wait_event(mddev->sb_wait,
			   !test_bit(MD_SB_CHANGE_PENDING, &mddev->sb_flags));
	/*
	 * By now a member that failed is either a failed disk -- the array is
	 * degraded and md keeps the bit set, the region is resynced when the
	 * member comes back -- or has the chunk in its on-disk bad-block list.
	 * The degraded state is all md's end_write goes by.
	 */
#ifndef RAIDKM_MD_COUNTS_BITMAP	/* else md core ends it with the bio */
	if (w->bitmap)
		raidkm_bitmap_endwrite(mddev, w->msect, w->chunk_sectors,
				       !nfail);
#endif

	/*
	 * The context goes back to the pool (this work item may be queued
	 * again from there, and then runs once this returns), and only then
	 * does the in-flight count drop: until it does, a quiesce -- and with
	 * it a stop of the array, which frees conf and the pool -- waits.
	 * After it, only mddev and the caller's bio are touched.
	 */
	raidkm_row_wctx_put(conf, w);
	raidkm_row_write_unfence(conf);
	md_write_end(mddev);
	bio_endio(raid_bio);
}

/* issue the member writes of a claimed row: one bio per member */
static void raidkm_row_write_submit(struct work_struct *work)
{
	struct raidkm_row_wctx *w = container_of(work, struct raidkm_row_wctx,
						 submit);
	struct mddev *mddev = w->conf->mddev;
	struct bio *raid_bio = w->raid_bio;
	unsigned int cs = w->chunk_sectors, len = cs << 9;
	/*
	 * Locals: a member that completes inside submit_bio_noacct() (a
	 * bio-based member does) can finish the row and free @w before the
	 * loop looks at it again -- nothing below reads @w after the last
	 * submit, which is why the loop stops at the last member written
	 * rather than looking past it for a gone one.
	 */
	const int k = w->k, last = w->last;
	struct blk_plug plug;
	int i;

	/* the bitmap bits for this row are on disk before its data is */
	if (w->bitmap)
		mddev->bitmap_ops->unplug(mddev, true);
	/* ... and so is its row map state */
	raidkm_rowmap_wait_row(w->conf, w->msect);
	atomic_set(&w->pending, w->k + w->m - w->nmissing);
	blk_start_plug(&plug);
	for (i = 0; i <= last; i++) {
		struct md_rdev *rdev = w->mw[i].rdev;
		struct bio *bi;

		if (!rdev)
			continue;	/* gone: not written */
		if (i < k) {
			/* a data chunk: the caller's own pages */
			bi = bio_alloc_clone(rdev->bdev, raid_bio, GFP_NOIO,
					     &mddev->bio_set);
			bio_trim(bi, (w->base >> 9) + i * cs, cs);
			bi->bi_opf = w->opf;
		} else {
			struct raidkm_row_buf *pb = &w->pbuf[i - k];

			bi = bio_alloc_bioset(rdev->bdev,
					      raidkm_row_buf_nr_vecs(pb), w->opf,
					      GFP_NOIO, &mddev->bio_set);
			raidkm_row_buf_add_to_bio(bi, pb, len);
		}
		bi->bi_iter.bi_sector = w->msect + rdev->data_offset;
		bi->bi_end_io = raidkm_row_write_endio;
		bi->bi_private = &w->mw[i];
		submit_bio_noacct(bi);
	}
	blk_finish_plug(&plug);
}

/*
 * Undo raidkm_row_write_prep(): the row is not written.  Called in
 * make_request context, so conf stays valid after the unfence.
 */
static void raidkm_row_write_unprep(struct r5conf *conf,
				    struct raidkm_row_wctx *w)
{
	int i;

	raidkm_row_write_unlock(conf, w);
	raidkm_row_write_unfence(conf);
	for (i = 0; i < w->k + w->m; i++)
		if (w->mw[i].rdev) {
			rdev_dec_pending(w->mw[i].rdev, conf->mddev);
			w->mw[i].rdev = NULL;
		}
	raidkm_row_wctx_put(conf, w);
}

/*
 * Get the row of @raid_bio that starts at array sector @logical ready to
 * write: its members pinned, its stripes claimed, a context to do it in.
 * Nothing is written yet.  NULL = the row cannot go through the row path now
 * (counted); nothing is held.
 */
static struct raidkm_row_wctx *
raidkm_row_write_prep(struct mddev *mddev, struct bio *raid_bio,
		      sector_t logical)
{
	struct r5conf *conf = mddev->private;
	unsigned int base = (logical - raid_bio->bi_iter.bi_sector) << 9;
	struct raidkm_row_wctx *w;
	unsigned int cs, len, seq;
	sector_t msect, row;
	int n, m, k, dd_idx, pd, i;
	bool bad;

	/*
	 * The geometry and the row's place in it, read under the reshape
	 * seqcount.  A reshape starting meanwhile can make them disagree:
	 * that is a decline, not a layout bug, so warn only if the seqcount
	 * held.
	 */
	seq = read_seqcount_begin(&conf->gen_lock);
	n = READ_ONCE(conf->raid_disks);
	m = READ_ONCE(conf->m);
	k = n - m;
	cs = READ_ONCE(conf->chunk_sectors);
	len = cs << 9;
	msect = raid5_compute_sector(conf, logical, 0, &dd_idx, NULL);
	row = msect;
	bad = sector_div(row, cs) != 0;
	pd = conf->rotating ? n - 1 - (int)sector_div(row, n) : k;
	/* the row's first sector is data index 0: if the layout disagrees,
	 * this path's slot map is wrong for it and must not write */
	bad |= (dd_idx - pd - m + 2 * n) % n != 0;
	if (bad) {
		WARN_ON_ONCE(!read_seqcount_retry(&conf->gen_lock, seq));
		return NULL;
	}
	/* m > 2 encodes with the stripe path's own tables */
	if ((m != 2 || k < 2) && !conf->ec_g_tbls_gfni && !conf->ec_g_tbls_base)
		return NULL;

	if (!raidkm_row_write_bvecs_ok(raid_bio, base, k * len)) {
		atomic64_inc(&conf->row_write_declined);
		return NULL;
	}

	w = raidkm_row_wctx_get(conf, k, m);
	if (!w) {
		atomic64_inc(&conf->row_write_nobuf);
		return NULL;
	}
	w->raid_bio = raid_bio;
	w->msect = msect;
	w->base = base;

	/* the members, by generator row: data index d at slot pd+m+d, parity
	 * index p at pd+p -- each one in sync and taking the whole chunk, or
	 * gone and not written at all */
	for (i = 0; i < k + m; i++) {
		w->mw[i].w = w;
		w->mw[i].failed = 0;
		w->mw[i].rdev = NULL;
	}
	w->nmissing = 0;
	w->last = -1;
	for (i = 0; i < k + m; i++) {
		int idx = i < k ? (pd + m + i) % n : (pd + i - k) % n;
		struct md_rdev *rdev = conf->disks[idx].rdev;

		/* the CRC key, written or not */
		w->mw[i].disk = idx;
		/* a replacement takes the slot's writes up to its
		 * recovery_offset, gone member or not: the stripe path's
		 * business (ops_run_io), even with no recovery running */
		if (conf->disks[idx].replacement)
			goto out_declined;
		/* gone: ops_run_io() leaves out a missing or Faulty member,
		 * and so does the row -- up to m of them */
		if (!rdev || test_bit(Faulty, &rdev->flags)) {
			if (++w->nmissing > m)
				goto out_declined;
			continue;
		}
		/* there but not (all) in sync -- a spare being recovered,
		 * which only the stripe path knows to write up to its
		 * recovery_offset -- or Blocked: the stripe path waits for it
		 * to be unblocked (md_wait_for_blocked_rdev) before writing to
		 * it */
		if (!test_bit(In_sync, &rdev->flags) ||
		    test_bit(Blocked, &rdev->flags))
			goto out_declined;
		atomic_inc(&rdev->nr_pending);
		w->mw[i].rdev = rdev;
		w->last = i;
		if (rk_has_badblock(rdev, msect, cs))
			goto out_declined;
	}

	/*
	 * The fence against sync passes: count ourselves, THEN look for one.
	 * raid5_sync_request() sees MD_RECOVERY_RUNNING set, THEN waits for the
	 * count to drain, so either we see its flag or it sees our count.
	 */
	atomic_inc(&conf->row_writes);
	smp_mb__after_atomic();
	w->wslot = NULL;
	w->row = raidkm_row_of(conf, msect);
	if (test_bit(MD_RECOVERY_RUNNING, &mddev->recovery) ||
	    !raidkm_row_write_lock(conf, w))
		goto out_busy;
	/*
	 * The in-flight count, THEN the quiesce: raid5_quiesce() sets
	 * conf->quiesce, THEN waits for the count, so it either sees us and
	 * waits for this row, or we see it here and give the row up -- and
	 * with it a reshape it may have begun.
	 */
	if (READ_ONCE(conf->quiesce) || conf->reshape_progress != MaxSector ||
	    read_seqcount_retry(&conf->gen_lock, seq))
		goto out_busy;
	/*
	 * Stash mode, again now that the row is ours: the check at admission
	 * (raidkm_row_write_ok) can be stale -- a stashed write may have
	 * started and finished in this row since, and a row write over its
	 * stripe would leave that record live but wrong (recovery would solve
	 * the stripe from it: found by a mixed ext4 crash run).  No new
	 * stripe-cache write can start in the row while we hold it.
	 */
	if (unlikely(conf->stash) && raidkm_stash_row_live(conf, w->row))
		goto out_busy;
	return w;

out_busy:
	atomic64_inc(&conf->row_write_busy);
	raidkm_row_write_unprep(conf, w);
	return NULL;
out_declined:
	atomic64_inc(&conf->row_write_declined);
	for (i = 0; i < k + m; i++)
		if (w->mw[i].rdev) {
			rdev_dec_pending(w->mw[i].rdev, mddev);
			w->mw[i].rdev = NULL;
		}
	raidkm_row_wctx_put(conf, w);
	return NULL;
}

/*
 * Write a row raidkm_row_write_prep() got ready: compute its parity from the
 * caller's pages and hand the member writes to a worker.  The caller's bio
 * completes when the row does (raidkm_row_write_done).
 */
static void raidkm_row_write_go(struct mddev *mddev,
				struct raidkm_row_wctx *w)
{
	struct r5conf *conf = mddev->private;
	struct bio *raid_bio = w->raid_bio;
	unsigned int len = w->chunk_sectors << 9, done;
	unsigned int bsize = RAID5_STRIPE_SIZE(conf);
	int k = w->k, m = w->m, i;

	/* row readers must not mix old and new members of this row */
	w->bucket = raidkm_row_bucket(conf, w->msect, 0);
	atomic_inc(&w->bucket->inflight);
	atomic_inc(&w->bucket->gen);

	/*
	 * Parity, straight from the caller's pages, one run at a time: a run
	 * is as long as every data chunk stays inside one bio_vec.  With a
	 * native checksum a run also stops at each block boundary, and the
	 * pass CRCs the data as it goes: a block's CRC chains over the runs
	 * that make it up, and is stored when the block is complete.
	 */
	for (i = 0; i < k; i++) {
		w->it[i] = raid_bio->bi_iter;
		bio_advance_iter(raid_bio, &w->it[i], w->base + i * len);
		w->crc[i] = 0;
	}
	for (done = 0; done < len; ) {
		unsigned int run = len - done;

		if (conf->csum)
			run = min(run, bsize - done % bsize);
		for (i = 0; i < k; i++) {
			struct bio_vec bv = mp_bvec_iter_bvec(raid_bio->bi_io_vec,
							      w->it[i]);

			run = min(run, bv.bv_len);
			w->src[i] = bvec_virt(&bv);
		}
		for (i = 0; i < m; i++)
			w->dst[i] = (unsigned char *)w->pbuf[i].addr + done;
		raidkm_row_encode(conf, run, k, m, w->src, w->dst);
		if (conf->csum)
			for (i = 0; i < k; i++)
				w->crc[i] = raidkm_crc32c(w->crc[i], w->src[i], run);
		for (i = 0; i < k; i++)
			bio_advance_iter_single(raid_bio, &w->it[i], run);
		done += run;
		if (conf->csum && !(done % bsize)) {
			unsigned long blk = raidkm_csum_blkidx(conf, w->msect) +
					    (done - 1) / bsize;

			for (i = 0; i < k; i++) {
				raidkm_csum_store(conf, w->mw[i].disk, blk,
						  raidkm_csum_fold(w->crc[i]));
				w->crc[i] = 0;
			}
		}
	}
	/* ... and the parity chunks, now that they are whole */
	for (i = 0; i < m; i++)
		raidkm_row_csum_store(conf, w->mw[k + i].disk, w->msect,
				      w->pbuf[i].addr, len);

	/*
	 * Write-intent bitmap: md core counted the caller's bio already, over
	 * the member rows it covers (md_clone_bio -> raidkm_bitmap_sector);
	 * where it does not, the row is counted here, for the chunk's member
	 * range, as the stripe path counts each stripe.  The bit must be on
	 * disk before any member write goes out: the submit worker flushes
	 * the bitmap first, where the stripe path parks the stripe on
	 * bitmap_list until raid5d does.
	 */
	w->bitmap = !!mddev->bitmap;
#ifndef RAIDKM_MD_COUNTS_BITMAP
	if (w->bitmap)
		raidkm_bitmap_startwrite(mddev, w->msect, w->chunk_sectors);
#endif
	md_write_inc(mddev, raid_bio);
	bio_inc_remaining(raid_bio);
	w->opf = REQ_OP_WRITE |
		 (raid_bio->bi_opf & (REQ_SYNC | REQ_FUA | REQ_META | REQ_PRIO));
	/*
	 * Not from here: this is md's make_request, and a bio submitted from
	 * inside it only goes on current->bio_list, to be sent after we
	 * return.  Until then the row stays claimed, so anything that makes
	 * this thread wait before it returns -- a stripe-cache write bouncing
	 * off a row another submitter claimed while that one waits on ours --
	 * would keep both rows' writes from ever leaving.  A worker sends them.
	 */
	if (w->nmissing)	/* @w may be reused once the submit is queued */
		atomic64_inc(&conf->row_write_degraded);
	queue_work(raidkm_row_wq, &w->submit);
	atomic64_inc(&conf->row_write_done);
}

#define RK_ROW_WRITE_BIO_ROWS	16	/* rows per bio the row path takes */

/*
 * Send @bi through the row path: true = taken, the row writes complete it;
 * false = nothing was written, the stripe cache takes all of it.
 *
 * All or nothing.  The bio must be made of whole rows, and every one of them
 * must be claimed before any is written.  A bio split between the two paths
 * could be handed back to md for a retry by the stripe cache
 * (STRIPE_WAIT_RESHAPE ends the clone: md_free_cloned_bio, or on RHEL 10.3
 * the completion handoff in raid5_make_request) while row writes
 * still hold it.  With 128 KiB chunks at 8+2 a bio is at most one row, so
 * this costs nothing there; with smaller rows it keeps unaligned bios off the
 * row path.
 */
static bool raidkm_row_write_bio(struct mddev *mddev, struct r5conf *conf,
				 struct bio *bi)
{
	unsigned int rowsz = conf->chunk_sectors * (conf->raid_disks - conf->m);
	struct raidkm_row_wctx *w[RK_ROW_WRITE_BIO_ROWS];
	sector_t start = bi->bi_iter.bi_sector, nrows = bio_sectors(bi);
	int i, n;

	if (sector_div(start, rowsz) || sector_div(nrows, rowsz) ||
	    !nrows || nrows > RK_ROW_WRITE_BIO_ROWS)
		return false;
	for (n = 0; n < nrows; n++) {
		w[n] = raidkm_row_write_prep(mddev, bi, bi->bi_iter.bi_sector +
					     (sector_t)n * rowsz);
		if (!w[n]) {
			for (i = 0; i < n; i++)
				raidkm_row_write_unprep(conf, w[i]);
			return false;
		}
	}
	for (i = 0; i < n; i++)
		raidkm_row_write_go(mddev, w[i]);
	return true;
}

/* degraded read entry: split at the chunk boundary like chunk_aligned_read */
/* ==== lost list (RAIDKM_LAYOUT_LOST): the row check and its gates ======= */

/*
 * A dirty array (resync not finished) may hold half-written stripes.  While
 * a member is missing, every row past the resync point is checked against
 * every surviving parity before its first use -- a read, a write, a discard
 * or a sync pass -- and the 4 KiB blocks that cannot be rebuilt go on the
 * lost list (raid_km_lost.h).  A read of a listed block fails; nothing
 * rebuilt from a half-written stripe is ever served.
 */
static bool raidkm_lost_gating(struct r5conf *conf)
{
	struct mddev *mddev = conf->mddev;

	return conf->lost && READ_ONCE(mddev->degraded) &&
	       READ_ONCE(mddev->recovery_cp) != MaxSector;
}

/* @row (member row) still needs its check */
static bool raidkm_lost_row_unchecked(struct r5conf *conf, u64 row)
{
	struct raidkm_lost *lo = conf->lost;

	if (row >= lo->nrows || test_bit(row, lo->verified))
		return false;
	return (sector_t)(row + 1) * conf->chunk_sectors >
	       READ_ONCE(conf->mddev->recovery_cp);
}

/* testing only: call every row checked without reading it, to show the
 * suites catch what an unchecked dirty degraded start would serve */
static bool lost_test_no_check;
module_param(lost_test_no_check, bool, 0644);
MODULE_PARM_DESC(lost_test_no_check,
		 "TESTING ONLY: skip the lost list's row check (serves what a forced dirty degraded start would)");

/* the generator every encode and decode uses (raidkm_row_decode's) */
static int raidkm_lost_matrix(struct r5conf *conf)
{
	int n = conf->raid_disks, m = conf->m, k = n - m;
	unsigned char *a = kmalloc(n * k, GFP_KERNEL);

	if (!a)
		return -ENOMEM;
	if (m <= RAIDKM_VANDERMONDE_MAX_M)
		gf_gen_rs_matrix(a, n, k);
	else
		gf_gen_cauchy1_matrix(a, n, k);
	conf->lost->gen_matrix = a;
	return 0;
}

struct rk_lost_vw;

struct rk_lost_rdio {
	struct rk_lost_vw	*w;
	int			col;
};

/* one row check: columns in generator order (data 0..k-1, then parity) */
struct rk_lost_vw {
	struct r5conf		*conf;
	int			n, k, m;
	atomic_t		pending;
	struct completion	done;
	int			member[RAIDKM_MAX_STRIPE_DISKS];
	struct md_rdev		*rdev[RAIDKM_MAX_STRIPE_DISKS];
	bool			ok[RAIDKM_MAX_STRIPE_DISKS];
	void			*buf[RAIDKM_MAX_STRIPE_DISKS];	/* vmalloc */
	void			*dec[RAIDKM_MAX_STRIPE_DISKS];	/* missing data */
	struct rk_lost_rdio	io[RAIDKM_MAX_STRIPE_DISKS];
	unsigned char		*src[RAIDKM_MAX_STRIPE_DISKS];
	unsigned char		*data[RAIDKM_MAX_STRIPE_DISKS];
	int			srow[RAIDKM_MAX_STRIPE_DISKS];
	void			*chk;
	unsigned int		span;			/* bytes per buffer */
	unsigned char		*b, *inv, *tbuf;	/* k*k, k*k, k*32 */
	/* what the check found, added only once the row held still */
	struct { sector_t msect; int member; } *ents;
	int			nents, maxents;
};

static void rk_lost_endio(struct bio *bio)
{
	struct rk_lost_rdio *io = bio->bi_private;
	struct rk_lost_vw *w = io->w;

	if (bio->bi_status)
		w->ok[io->col] = false;
	bio_put(bio);
	if (atomic_dec_and_test(&w->pending))
		complete(&w->done);
}

/*
 * Check member sectors [base + off, + len) of the row.  The missing data
 * columns are rebuilt from the first k columns that read, and every other
 * column that read is re-encoded and compared, per 4 KiB block.  A block
 * where any comparison fails -- or that has no column left to compare with
 * -- goes on the list for every data column that could not be read.
 * Returns how many blocks were added, or -errno.  Worker context.
 */
static int raidkm_lost_verify_span(struct rk_lost_vw *w, sector_t base,
				   sector_t off, unsigned int len)
{
	struct r5conf *conf = w->conf;
	struct raidkm_lost *lo = conf->lost;
	int n = w->n, k = w->k, i, j, d, nsrc = 0, nok = 0, added = 0;
	size_t bytes = (size_t)len << 9;
	sector_t s0 = base + off;
	unsigned int b, nblk = len >> 3;
	bool miss_data = false;
	DECLARE_BITMAP(torn, 256);

	bitmap_zero(torn, 256);
	atomic_set(&w->pending, 1);
	init_completion(&w->done);
	for (i = 0; i < n; i++) {
		struct md_rdev *rdev = w->rdev[i];
		struct bio *bio;
		size_t off;

		w->ok[i] = rdev && raidkm_row_member_ok(rdev, s0, s0 + len) &&
			   !rk_has_badblock(rdev, s0, len);
		if (!w->ok[i])
			continue;
		bio = bio_alloc(rdev->bdev, DIV_ROUND_UP(bytes, PAGE_SIZE) + 1,
				REQ_OP_READ, GFP_NOIO);
		bio->bi_iter.bi_sector = rdev->data_offset + s0;
		for (off = 0; off < bytes; ) {
			void *a = (u8 *)w->buf[i] + off;
			size_t l = min_t(size_t, bytes - off,
					 PAGE_SIZE - offset_in_page(a));

			__bio_add_page(bio, is_vmalloc_addr(a) ?
				       vmalloc_to_page(a) : virt_to_page(a),
				       l, offset_in_page(a));
			off += l;
		}
		w->io[i].w = w;
		w->io[i].col = i;
		bio->bi_private = &w->io[i];
		bio->bi_end_io = rk_lost_endio;
		atomic_inc(&w->pending);
		submit_bio_noacct(bio);
	}
	if (atomic_dec_and_test(&w->pending))
		complete(&w->done);
	wait_for_completion_io(&w->done);

	for (i = 0; i < n; i++) {
		if (i < k && !w->ok[i])
			miss_data = true;
		nok += w->ok[i];
	}
	if (!miss_data)
		return 0;	/* every data column is on disk as it is */
	if (nok < k + 1)
		goto unverifiable;

	for (i = 0; i < n && nsrc < k; i++)
		if (w->ok[i]) {
			w->srow[nsrc] = i;
			w->src[nsrc] = w->buf[i];
			nsrc++;
		}
	for (j = 0; j < k; j++)
		for (d = 0; d < k; d++)
			w->b[j * k + d] = lo->gen_matrix[w->srow[j] * k + d];
	if (gf_invert_matrix(w->b, w->inv, k) < 0)
		goto unverifiable;
	for (d = 0; d < k; d++) {
		if (w->ok[d]) {
			w->data[d] = w->buf[d];
			continue;
		}
		if (!w->dec[d])
			w->dec[d] = kvmalloc(w->span, GFP_KERNEL);
		if (!w->dec[d])
			return -ENOMEM;
		w->data[d] = w->dec[d];
		raidkm_ec_row(w->inv + d * k, k, w->src, w->data[d], bytes,
			      NULL, NULL, w->tbuf, false, NULL, 0, NULL);
	}
	for (i = k; i < n; i++) {
		bool src = false;

		if (!w->ok[i])
			continue;
		for (j = 0; j < k; j++)
			if (w->srow[j] == i)
				src = true;
		if (src)
			continue;
		raidkm_ec_row(lo->gen_matrix + i * k, k, w->data,
			      w->chk, bytes, NULL, NULL, w->tbuf,
			      false, NULL, 0, NULL);
		for (b = 0; b < nblk; b++)
			if (memcmp((u8 *)w->chk + b * 4096,
				   (u8 *)w->buf[i] + b * 4096, 4096))
				__set_bit(b, torn);
	}
	goto record;

unverifiable:
	atomic64_inc(&lo->rows_unverifiable);
	bitmap_fill(torn, nblk);
record:
	for (b = 0; b < nblk; b++) {
		if (!test_bit(b, torn))
			continue;
		for (d = 0; d < k; d++) {
			if (w->ok[d])
				continue;
			if (WARN_ON_ONCE(w->nents >= w->maxents))
				return -ENOSPC;
			w->ents[w->nents].msect = s0 + b * 8;
			w->ents[w->nents].member = w->member[d];
			w->nents++;
			added++;
		}
	}
	return added;
}

#define RK_LOST_SPAN	2048	/* sectors per pass: one bio of 1 MiB at most */

/*
 * Writes already out in @row when its check begins -- checking can start
 * while they are, when a member fails under a resync -- would look like a
 * half-written stripe and list good blocks: let them land first.  Every
 * later write to the row passes the gate and waits for the check.  Bounded:
 * a write that cannot land (a member gone with it) is checked as it is.
 */
static void raidkm_lost_settle(struct r5conf *conf, u64 row, sector_t off,
			       sector_t len)
{
	struct raidkm_row_bucket *b =
		raidkm_row_bucket(conf, (sector_t)row * conf->chunk_sectors, 0);
	unsigned long end = jiffies + 30 * HZ;
	sector_t base = (sector_t)row * conf->chunk_sectors + off, sct;

	/* a whole row also waits for row writes and the row's write bucket
	 * (shared with other rows: a sync pass keeps it busy); a few stripes
	 * need only their own pending writes, below */
	if (len >= conf->chunk_sectors) {
		wait_event_timeout(conf->row_write_wait,
				   !atomic_read(&conf->row_writes), 30 * HZ);
		while (atomic_read(&b->inflight) && time_before(jiffies, end))
			msleep(1);
	}
	/* and the writes still queued in the stripe cache for the range */
	for (sct = base; sct < base + len &&
	     time_before(jiffies, end); ) {
		int hash = stripe_hash_locks_hash(conf, sct, 0);
		struct stripe_head *sh;
		bool busy = false;
		int i;

		spin_lock_irq(conf->hash_locks + hash);
		sh = __find_stripe(conf, sct, conf->generation, 0);
		if (sh)
			for (i = 0; i < sh->disks && !busy; i++)
				busy = READ_ONCE(sh->dev[i].towrite) ||
				       READ_ONCE(sh->dev[i].written);
		spin_unlock_irq(conf->hash_locks + hash);
		if (busy)
			msleep(1);
		else
			sct += RAID5_STRIPE_SECTORS(conf);
	}
}

static void raidkm_lost_row_settle(struct r5conf *conf, u64 row)
{
	raidkm_lost_settle(conf, row, 0, conf->chunk_sectors);
}

static void rk_lost_vw_free(struct rk_lost_vw *w)
{
	int i;

	for (i = 0; i < w->n; i++) {
		kvfree(w->buf[i]);
		kvfree(w->dec[i]);
		w->buf[i] = w->dec[i] = NULL;
	}
	kvfree(w->chk);
	w->chk = NULL;
}

/*
 * Buffers for every column read; rebuilt data on demand (missing only).
 * kvmalloc: a small check (a few stripes) takes slab memory -- vmalloc and
 * its vfree TLB flushes, thousands of times a second, were the cost of a
 * small check -- and a whole row falls back to vmalloc.  GFP_KERNEL in the
 * worker's memalloc_noio scope.
 */
static int rk_lost_vw_alloc(struct rk_lost_vw *w, unsigned int span)
{
	int i;

	w->span = span << 9;
	for (i = 0; i < w->n; i++) {
		if (!w->rdev[i])
			continue;
		w->buf[i] = kvmalloc(w->span, GFP_KERNEL);
		if (!w->buf[i])
			return -ENOMEM;
	}
	w->chk = kvmalloc(w->span, GFP_KERNEL);
	return w->chk ? 0 : -ENOMEM;
}

/* check [@off0, +@len0) of member row @row; a block it lists is on disk
 * before it returns 0 */
static int raidkm_lost_check(struct r5conf *conf, u64 row, sector_t off0,
			     sector_t len0)
{
	struct mddev *mddev = conf->mddev;
	int n = conf->raid_disks, m = conf->m, k = n - m, i, ret, added = 0;
	sector_t base = (sector_t)row * conf->chunk_sectors, off;
	unsigned int span = min_t(unsigned int, len0, RK_LOST_SPAN);
	struct rk_lost_vw *w;
	u64 r = row;
	int pd = conf->rotating ? n - 1 - (int)do_div(r, n) : k;
	int tries;

	if (lost_test_no_check)
		return 0;
	raidkm_lost_settle(conf, row, off0, len0);
	w = kvzalloc(sizeof(*w) + 2 * k * k + k * 32, GFP_NOIO);
	if (!w)
		return -ENOMEM;
	w->conf = conf;
	w->n = n;
	w->k = k;
	w->m = m;
	w->b = (unsigned char *)(w + 1);
	w->inv = w->b + k * k;
	w->tbuf = w->inv + k * k;
	rcu_read_lock();
	for (i = 0; i < n; i++) {
		struct md_rdev *rdev;

		w->member[i] = raidkm_row_member_idx(conf, 0, base, pd, k, m, i);
		rdev = READ_ONCE(conf->disks[w->member[i]].rdev);
		if (rdev && !test_bit(Faulty, &rdev->flags) && rdev->bdev) {
			atomic_inc(&rdev->nr_pending);
			w->rdev[i] = rdev;
		}
	}
	rcu_read_unlock();
	ret = rk_lost_vw_alloc(w, span);
	if (ret)
		goto out;
	w->maxents = (conf->chunk_sectors >> 3) * m;
	w->ents = kvmalloc_array(w->maxents, sizeof(*w->ents), GFP_NOIO);
	if (!w->ents) {
		ret = -ENOMEM;
		goto out;
	}
	/*
	 * A stripe write that starts in the row while it is read (the bucket
	 * generation moves) can make a good block look torn: read it again.
	 * After a few tries take what was seen -- that can only list too much.
	 */
	for (tries = 0; tries < 5; tries++) {
		struct raidkm_row_bucket *bk = raidkm_row_bucket(conf, base, 0);
		int g0;

		if (tries)
			raidkm_lost_settle(conf, row, off0, len0);
		g0 = atomic_read(&bk->gen);
		w->nents = 0;
		added = 0;
		for (off = off0; off < off0 + len0; off += span) {
			ret = raidkm_lost_verify_span(w, base, off,
					min_t(sector_t, span, off0 + len0 - off));
			if (ret < 0)
				goto out;
			added += ret;
		}
		if (!added || len0 < conf->chunk_sectors ||
		    (atomic_read(&bk->gen) == g0 &&
		     !atomic_read(&bk->inflight)))
			break;
	}
	for (i = 0; i < w->nents; i++) {
		ret = raidkm_lost_add(conf, w->ents[i].msect,
				      w->ents[i].member);
		if (ret)
			goto out;
	}
	ret = added ? raidkm_lost_save(conf) : 0;
	if (added)
		pr_warn_ratelimited("md/raid:%s: lost list: row %llu: %d block(s) cannot be rebuilt (half-written stripes)\n",
				    mdname(mddev), (unsigned long long)row, added);
out:
	rk_lost_vw_free(w);
	for (i = 0; i < n; i++)
		if (w->rdev[i])
			rdev_dec_pending(w->rdev[i], mddev);
	kvfree(w->ents);
	kvfree(w);
	return ret;
}

static int raidkm_lost_verify_row(struct r5conf *conf, u64 row)
{
	return raidkm_lost_check(conf, row, 0, conf->chunk_sectors);
}

static int rk_lost_rw4k(struct md_rdev *rdev, sector_t msect, struct page *pg,
			blk_opf_t op);

/*
 * Stash mode recovery, one 4 KiB stripe (raid_km-stash.c found its newest
 * record).  Each present block's version comes from its xxh64 against the
 * record (not a crc: a block that ends in its own crc32c -- filesystem
 * metadata -- has the same crc32c in every version).  First the stripe at the new version: written columns from the
 * stash or from a block that is new, parities that are new; then at the
 * old one.  With k known columns the rest is solved, every other known
 * column must agree, and each present member's block is written (FUA) where
 * it differs.  1 = new version, 2 = old, 0 = left to the lost list.  At
 * start, before any write; a read-only start serves reads first, so the
 * row is claimed from the stripe cache (raidkm_row_write_lock drops what
 * it cached) while its blocks change underneath.
 */
/* testing: log every record recovery applies (raidkm_stash_apply) */
static bool stash_debug;
module_param(stash_debug, bool, 0644);
MODULE_PARM_DESC(stash_debug, "TESTING: log each stash record recovery applies");

int raidkm_stash_apply(struct r5conf *conf, struct rk_stash_fix *fx)
{
	struct raidkm_lost *lo = conf->lost;
	struct mddev *mddev = conf->mddev;
	int n = conf->raid_disks, m = conf->m, k = n - m;
	int i, j, d, v, nk, ret = 0, pd = fx->pd_idx;
	sector_t s = fx->sector;
	struct rk_sa {
		struct md_rdev		*rdev;
		struct page		*pg;
		bool			ok;
		u64			h;
		const struct rk_stash_ent *e;
		const void		*known;
	} *c;
	struct page **dec = NULL, *chk = NULL;
	unsigned char *mat = NULL, **src = NULL, **data = NULL;
	int *srow = NULL;
	u64 known = 0, wrote = 0;	/* stash_debug only, columns < 64 */
	struct raidkm_row_wctx *w = NULL;

	if (!lo || !lo->gen_matrix || conf->dcl || fx->nent > n || pd >= n)
		return 0;
	c = kcalloc(n, sizeof(*c), GFP_KERNEL);
	dec = kcalloc(k, sizeof(*dec), GFP_KERNEL);
	src = kcalloc(k, sizeof(*src), GFP_KERNEL);
	data = kcalloc(k, sizeof(*data), GFP_KERNEL);
	srow = kcalloc(k, sizeof(*srow), GFP_KERNEL);
	mat = kmalloc(2 * k * k + k * 32, GFP_KERNEL);
	chk = alloc_page(GFP_KERNEL);
	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (!c || !dec || !src || !data || !srow || !mat || !chk || !w) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < fx->nent; i++) {
		const struct rk_stash_ent *e = &fx->e[i];

		if (e->gidx >= n)
			goto out;
		c[e->gidx].e = e;
	}
	/* nothing in the stripe cache works on the row, and nothing it
	 * cached of the stripe survives the rewrite */
	w->row = div_u64(s, conf->chunk_sectors);
	w->msect = (sector_t)w->row * conf->chunk_sectors;
	/* counted first: raidkm_row_wlocked() ignores the slots while
	 * row_writes is 0 */
	atomic_inc(&conf->row_writes);
	smp_mb__after_atomic();
	while (!raidkm_row_write_lock(conf, w))
		msleep(1);
	for (i = 0; i < n; i++) {
		int member = i < k ? (pd + m + i) % n : (pd + i - k) % n;
		struct md_rdev *rdev;

		if (c[i].e && c[i].e->member != member)
			goto out;	/* not this layout: do not trust it */
		rcu_read_lock();
		rdev = READ_ONCE(conf->disks[member].rdev);
		if (rdev && (test_bit(Faulty, &rdev->flags) || !rdev->bdev ||
			     !raidkm_row_member_ok(rdev, s, s + 8) ||
			     rk_has_badblock(rdev, s, 8)))
			rdev = NULL;
		if (rdev)
			atomic_inc(&rdev->nr_pending);
		rcu_read_unlock();
		c[i].rdev = rdev;
		if (!rdev)
			continue;
		c[i].pg = alloc_page(GFP_KERNEL);
		if (!c[i].pg) {
			ret = -ENOMEM;
			goto out;
		}
		c[i].ok = !rk_lost_rw4k(rdev, s, c[i].pg, REQ_OP_READ);
		if (c[i].ok)
			c[i].h = raidkm_stash_hash(page_address(c[i].pg), 4096);
	}
	for (v = 1; v <= 2 && !ret; v++) {
		unsigned char *b = mat, *inv = mat + k * k, *tbuf = mat + 2 * k * k;
		bool bad = false;

		known = 0;

		nk = 0;
		for (i = 0; i < n; i++) {
			const struct rk_stash_ent *e = c[i].e;
			const void *val = NULL;
			void *disk = c[i].ok ? page_address(c[i].pg) : NULL;

			if (i < k && !e) {
				val = disk;		/* untouched column */
			} else if (e && v == 1) {
				if (i < k && fx->stash[i])
					val = fx->stash[i];
				else if (disk &&
					 c[i].h == le64_to_cpu(e->new_h))
					val = disk;
			} else if (e && (e->flags & RK_STASH_E_OLD) && disk &&
				   c[i].h == le64_to_cpu(e->old_h)) {
				val = disk;
			}
			c[i].known = val;
			if (val && i < 64)
				known |= 1ULL << i;
			if (val && nk < k) {
				srow[nk] = i;
				src[nk] = (unsigned char *)val;
				nk++;
			}
		}
		if (nk < k)
			continue;
		for (j = 0; j < k; j++)
			for (d = 0; d < k; d++)
				b[j * k + d] = lo->gen_matrix[srow[j] * k + d];
		if (gf_invert_matrix(b, inv, k) < 0)
			continue;
		for (d = 0; d < k; d++) {
			if (c[d].known) {
				data[d] = (unsigned char *)c[d].known;
				continue;
			}
			if (!dec[d])
				dec[d] = alloc_page(GFP_KERNEL);
			if (!dec[d]) {
				ret = -ENOMEM;
				break;
			}
			data[d] = page_address(dec[d]);
			raidkm_ec_row(inv + d * k, k, src, data[d], 4096,
				      NULL, NULL, tbuf, false, NULL, 0, NULL);
		}
		if (ret)
			break;
		/* every other known parity must agree */
		for (i = k; i < n && !bad; i++) {
			if (!c[i].known)
				continue;
			raidkm_ec_row(lo->gen_matrix + i * k, k, data,
				      page_address(chk), 4096, NULL, NULL, tbuf,
				      false, NULL, 0, NULL);
			bad = memcmp(page_address(chk), c[i].known, 4096);
		}
		if (bad)
			continue;
		for (i = 0; i < n; i++) {
			const void *want;

			if (!c[i].rdev)
				continue;
			if (i < k) {
				want = data[i];
			} else {
				raidkm_ec_row(lo->gen_matrix + i * k, k, data,
					      page_address(chk), 4096, NULL, NULL,
					      tbuf, false, NULL, 0, NULL);
				want = page_address(chk);
			}
			if (c[i].ok && !memcmp(page_address(c[i].pg), want, 4096))
				continue;
			if (i < 64)
				wrote |= 1ULL << i;
			memcpy(page_address(c[i].pg), want, 4096);
			if (rk_lost_rw4k(c[i].rdev, s, c[i].pg,
					 REQ_OP_WRITE | REQ_FUA | REQ_SYNC))
				md_error(mddev, c[i].rdev);
		}
		ret = v;
		break;
	}
out:
	if (READ_ONCE(stash_debug) && c) {
		u64 rec = 0, present = 0, stashed = 0;

		for (i = 0; i < fx->nent; i++)
			if (fx->e[i].gidx < 64)
				rec |= 1ULL << fx->e[i].gidx;
		for (i = 0; i < n && i < 64; i++) {
			if (c[i].rdev)
				present |= 1ULL << i;
			if (i < k && fx->stash[i])
				stashed |= 1ULL << i;
		}
		pr_info("md/raid:%s: stash dbg: sector %llu pd %d -> %d rec %llx present %llx stash %llx known %llx wrote %llx\n",
			mdname(mddev), (unsigned long long)s, pd, ret,
			rec, present, stashed, known, wrote);
	}
	if (c) {
		for (i = 0; i < n; i++) {
			if (c[i].pg)
				__free_page(c[i].pg);
			if (c[i].rdev)
				rdev_dec_pending(c[i].rdev, mddev);
		}
	}
	if (w) {
		if (w->wslot) {
			raidkm_row_write_unlock(conf, w);
			raidkm_row_write_unfence(conf);
		}
		kfree(w);
	}
	for (d = 0; dec && d < k; d++)
		if (dec[d])
			__free_page(dec[d]);
	if (chk)
		__free_page(chk);
	kfree(mat);
	kfree(srow);
	kfree(data);
	kfree(src);
	kfree(dec);
	kfree(c);
	return ret;
}


/* one 4 KiB block of a member, synchronously (worker context) */
static int rk_lost_rw4k(struct md_rdev *rdev, sector_t msect, struct page *pg,
			blk_opf_t op)
{
	struct bio *bio = bio_alloc(rdev->bdev, 1, op, GFP_NOIO);
	int ret;

	bio->bi_iter.bi_sector = rdev->data_offset + msect;
	__bio_add_page(bio, pg, 4096, 0);
	ret = submit_bio_wait(bio);
	bio_put(bio);
	return ret;
}

/*
 * Restore member row @row: a member that dropped out with the crash its
 * entries came from (raidkm_lost_member_current) is back with its data,
 * and its copy of a restorable block is the right data -- nothing wrote the
 * block since it was listed (raidkm_lost_make_final).  The stripe's parity is
 * rewritten from the data columns, that copy included, and then the entry
 * goes; md's recovery that follows rebuilds the member's block from a
 * stripe that now agrees with it.
 *
 * Only while the member is still behind that block (not In_sync, recovery
 * not past it), only from columns that are in sync there with no bad block,
 * and with the row claimed from the stripe cache (raidkm_row_write_lock:
 * nothing works on it, and its cached pages are dropped).  A block that
 * cannot be restored becomes FINAL: it stays listed, and recovery may
 * rebuild it.  The list is on disk before this returns.  Worker context,
 * under the row's lock, after raidkm_lost_row_settle().
 */
static int raidkm_lost_restore_row(struct r5conf *conf, u64 row)
{
	struct mddev *mddev = conf->mddev;
	struct raidkm_lost *lo = conf->lost;
	int n = conf->raid_disks, m = conf->m, k = n - m, i, cx, nent = 0, e;
	int restored = 0, changed = 0, ret = 0;
	sector_t base = (sector_t)row * conf->chunk_sectors;
	unsigned long key, last;
	u64 r = row;
	int pd = conf->rotating ? n - 1 - (int)do_div(r, n) : k;
	struct {
		int		member[RAIDKM_MAX_STRIPE_DISKS];
		struct md_rdev	*rdev[RAIDKM_MAX_STRIPE_DISKS];
		struct page	*pg[RAIDKM_MAX_STRIPE_DISKS];
		unsigned char	*data[RAIDKM_MAX_STRIPE_DISKS];
	} *rs;
	struct raidkm_row_wctx *w = NULL;
	struct page *out = NULL;
	unsigned char *tbuf = NULL;
	sector_t *ents = NULL;
	int *emem = NULL;
	void *v;

	if (READ_ONCE(mddev->ro))
		return 0;
	rs = kzalloc(sizeof(*rs), GFP_NOIO);
	key = rk_lost_key(base, 0);
	last = rk_lost_key(base + conf->chunk_sectors, 0) - 1;
	ents = kvmalloc_array(conf->chunk_sectors >> 3, sizeof(*ents) * m,
			      GFP_NOIO);
	emem = kvmalloc_array(conf->chunk_sectors >> 3, sizeof(*emem) * m,
			      GFP_NOIO);
	tbuf = kmalloc(k * 32, GFP_NOIO);
	out = alloc_page(GFP_NOIO);
	w = kzalloc(sizeof(*w), GFP_NOIO);
	if (!rs || !ents || !emem || !tbuf || !out || !w) {
		ret = -ENOMEM;
		goto out;
	}
	xa_for_each_range(&lo->map, key, v, key, last) {
		if (xa_to_value(v) != RK_LOST_RESTORABLE ||
		    !test_bit(key & 0xff, lo->returning))
			continue;
		if (nent >= (int)(conf->chunk_sectors >> 3) * m)
			break;
		ents[nent] = (key >> 8) << 3;
		emem[nent] = key & 0xff;
		nent++;
	}
	if (!nent)
		goto out;
	rcu_read_lock();
	for (i = 0; i < n; i++) {
		struct md_rdev *rd;

		rs->member[i] = raidkm_row_member_idx(conf, 0, base, pd, k, m, i);
		rd = READ_ONCE(conf->disks[rs->member[i]].rdev);
		if (rd && !test_bit(Faulty, &rd->flags) && rd->bdev) {
			atomic_inc(&rd->nr_pending);
			rs->rdev[i] = rd;
		}
	}
	rcu_read_unlock();
	for (i = 0; i < n; i++) {
		rs->pg[i] = alloc_page(GFP_NOIO);
		if (!rs->pg[i]) {
			ret = -ENOMEM;
			goto out;
		}
		rs->data[i] = page_address(rs->pg[i]);
	}
	/* the stripe cache keeps off the row while its parity changes */
	w->row = row;
	w->msect = base;
	atomic_inc(&conf->row_writes);	/* or the slot is ignored */
	smp_mb__after_atomic();
	while (!raidkm_row_write_lock(conf, w))
		msleep(1);
	for (e = 0; e < nent; e++) {
		sector_t ms = ents[e];
		struct md_rdev *x;
		bool ok = true;

		for (cx = 0; cx < n && rs->member[cx] != emem[e]; cx++)
			;
		x = cx < n ? rs->rdev[cx] : NULL;
		/* the returning member, still behind this block */
		ok = cx < k && x && !test_bit(In_sync, &x->flags) &&
		     x->recovery_offset <= ms && !rk_has_badblock(x, ms, 8);
		/* every data column read: the returning member's, and the
		 * others only where they are in sync, with no bad block */
		for (i = 0; i < k && ok; i++) {
			struct md_rdev *rd = rs->rdev[i];

			ok = rd && (i == cx ||
				    (raidkm_row_member_ok(rd, ms, ms + 8) &&
				     !rk_has_badblock(rd, ms, 8))) &&
			     !rk_lost_rw4k(rd, ms, rs->pg[i], REQ_OP_READ);
		}
		/* each parity from the data, to every parity member there is */
		for (i = k; i < n && ok; i++) {
			if (!rs->rdev[i])
				continue;
			raidkm_ec_row(lo->gen_matrix + i * k, k, rs->data,
				      page_address(out), 4096, NULL, NULL, tbuf,
				      false, NULL, 0, NULL);
			if (rk_lost_rw4k(rs->rdev[i], ms, out,
					 REQ_OP_WRITE | REQ_SYNC | REQ_FUA)) {
				md_error(mddev, rs->rdev[i]);
				ok = false;
			}
		}
		if (!ok) {
			/* not restorable after all: keep it listed for good */
			if (raidkm_lost_make_final(conf, ms, emem[e]))
				changed++;
			atomic64_inc(&lo->restore_skipped);
			continue;
		}
		raidkm_lost_clear(conf, ms, 8, emem[e]);
		changed++;
		restored++;
		atomic64_inc(&lo->restored);
	}
	raidkm_row_write_unlock(conf, w);
	raidkm_row_write_unfence(conf);
	/* on disk before recovery may rebuild these blocks */
	if (changed)
		ret = raidkm_lost_save(conf);
	if (restored)
		pr_info_ratelimited("md/raid:%s: lost list: row %llu: %d block(s) restored from the returning member\n",
				    mdname(mddev), (unsigned long long)row, restored);
out:
	for (i = 0; rs && i < n; i++) {
		if (rs->pg[i])
			__free_page(rs->pg[i]);
		if (rs->rdev[i])
			rdev_dec_pending(rs->rdev[i], mddev);
	}
	if (out)
		__free_page(out);
	kfree(w);
	kfree(tbuf);
	kvfree(ents);
	kvfree(emem);
	kfree(rs);
	return ret;
}

/* ---- stripes of an unchecked row a small bio has checked ---- */

/* all of [@lo, @hi) (member sectors in the row) checked already */
static bool rk_lost_spans_done(struct r5conf *conf, u64 row, sector_t lo,
			       sector_t hi)
{
	struct rk_lost_spans *sp;
	sector_t b;
	bool done = true;

	rcu_read_lock();
	sp = xa_load(&conf->lost->spans, row);
	for (b = lo >> 3; b < (hi + 7) >> 3 && done; b++)
		done = sp && test_bit(b, sp->bits);
	rcu_read_unlock();
	return done;
}

/* under the row's lock */
static void rk_lost_spans_mark(struct r5conf *conf, u64 row, sector_t lo,
			       sector_t hi)
{
	struct raidkm_lost *lo_ = conf->lost;
	struct rk_lost_spans *sp = xa_load(&lo_->spans, row);
	sector_t b;

	if (!sp) {
		sp = kzalloc(struct_size(sp, bits,
				BITS_TO_LONGS(conf->chunk_sectors >> 3)),
			     GFP_NOIO);
		if (!sp || xa_is_err(xa_store(&lo_->spans, row, sp, GFP_NOIO))) {
			kfree(sp);
			return;		/* only costs a check again */
		}
	}
	for (b = lo >> 3; b < (hi + 7) >> 3; b++)
		set_bit(b, sp->bits);
}

/* the whole row is checked: its stripe marks go (under the row's lock) */
static void rk_lost_spans_drop(struct r5conf *conf, u64 row)
{
	struct rk_lost_spans *sp = xa_erase(&conf->lost->spans, row);

	if (sp)
		kfree_rcu(sp, rcu);
}

struct rk_lost_job {
	struct work_struct	work;
	struct r5conf		*conf;
	u64			row;
	bool			verify, restore;
	sector_t		off, len;	/* span check: len != 0 */
	int			ret;
	struct completion	done;
};

static void rk_lost_job_fn(struct work_struct *work)
{
	struct rk_lost_job *j = container_of(work, struct rk_lost_job, work);
	unsigned int noio = memalloc_noio_save();

	if (j->len)
		j->ret = raidkm_lost_check(j->conf, j->row, j->off, j->len);
	else
		j->ret = j->verify ? raidkm_lost_verify_row(j->conf, j->row) : 0;
	/* a block the check just listed for a returning member is restored
	 * now, before recovery can rebuild it from the torn stripe */
	if (!j->ret && (j->restore ||
			raidkm_lost_row_restorable(j->conf, j->row))) {
		raidkm_lost_row_settle(j->conf, j->row);
		j->ret = raidkm_lost_restore_row(j->conf, j->row);
	}
	memalloc_noio_restore(noio);
	complete(&j->done);
}

struct rk_lost_sjob {
	struct work_struct	work;
	struct r5conf		*conf;
	int			ret;
	struct completion	done;
};

static void rk_lost_sjob_fn(struct work_struct *work)
{
	struct rk_lost_sjob *j = container_of(work, struct rk_lost_sjob, work);
	unsigned int noio = memalloc_noio_save();

	j->ret = raidkm_lost_save(j->conf);
	memalloc_noio_restore(noio);
	complete(&j->done);
}

/* raidkm_lost_save() from a caller that may be inside submit_bio */
static int raidkm_lost_save_wait(struct r5conf *conf)
{
	struct rk_lost_sjob j;

	INIT_WORK_ONSTACK(&j.work, rk_lost_sjob_fn);
	init_completion(&j.done);
	j.conf = conf;
	queue_work(conf->lost->wq, &j.work);
	wait_for_completion(&j.done);
	destroy_work_on_stack(&j.work);
	return j.ret;
}

/*
 * Run a job and wait for it: on lo->wq, unless we are a workqueue worker
 * already (a deferred bio, rk_lost_defer_fn) -- no submit_bio context to
 * escape there, and the hop would only add a context switch.
 */
static void raidkm_lost_run_job(struct raidkm_lost *lo, struct rk_lost_job *j)
{
	if (current->flags & PF_WQ_WORKER) {
		rk_lost_job_fn(&j->work);
		destroy_work_on_stack(&j->work);
		return;
	}
	queue_work(lo->wq, &j->work);
	wait_for_completion(&j->done);
	destroy_work_on_stack(&j->work);
}

/*
 * Check @row once.  The check runs on lo->wq: a caller inside the array's
 * own submit_bio (raid5_make_request) has current->bio_list set, so reads
 * it submitted itself would not go out until it returned.
 */
static int raidkm_lost_gate_row(struct r5conf *conf, u64 row)
{
	struct raidkm_lost *lo = conf->lost;
	struct mutex *l = &lo->vlock[row & (RK_LOST_VLOCKS - 1)];
	struct rk_lost_job j;
	int ret = 0;

	mutex_lock(l);
	j.len = 0;
	j.verify = raidkm_lost_gating(conf) &&
		   raidkm_lost_row_unchecked(conf, row);
	j.restore = raidkm_lost_row_restorable(conf, row);
	if (j.verify || j.restore) {
		INIT_WORK_ONSTACK(&j.work, rk_lost_job_fn);
		init_completion(&j.done);
		j.conf = conf;
		j.row = row;
		raidkm_lost_run_job(lo, &j);
		ret = j.ret;
		if (!ret && j.verify) {
			set_bit(row, lo->verified);
			rk_lost_spans_drop(conf, row);
			atomic64_inc(&lo->rows_verified);
		}
	}
	mutex_unlock(l);
	return ret;
}

/*
 * A bio smaller than a row checks only the stripes it touches (member
 * sectors [@off, +@len) of the row, every column): what a degraded read of
 * them costs, not a whole row.  The row stays unchecked for the next one.
 * A block it lists is on disk before it returns.
 */
static int raidkm_lost_gate_span(struct r5conf *conf, u64 row, sector_t off,
				 sector_t len)
{
	struct raidkm_lost *lo = conf->lost;
	struct mutex *l = &lo->vlock[row & (RK_LOST_VLOCKS - 1)];
	struct rk_lost_job j;
	int ret = 0;

	mutex_lock(l);
	if (raidkm_lost_gating(conf) && raidkm_lost_row_unchecked(conf, row) &&
	    !rk_lost_spans_done(conf, row, off, off + len)) {
		INIT_WORK_ONSTACK(&j.work, rk_lost_job_fn);
		init_completion(&j.done);
		j.conf = conf;
		j.row = row;
		j.verify = true;
		j.restore = false;
		j.off = off;
		j.len = len;
		raidkm_lost_run_job(lo, &j);
		ret = j.ret;
		if (!ret)
			rk_lost_spans_mark(conf, row, off, off + len);
	}
	mutex_unlock(l);
	return ret;
}

/*
 * Does @bi need a check, a restore, a FINAL mark or a save before it can go
 * on?  Cheap and never sleeps: raid5_make_request() then hands the bio to
 * a worker (raidkm_lost_defer) instead of making the submitter wait --
 * waiting in submit_bio collapses an io_submit queue to one I/O per thread.
 */
static bool raidkm_lost_bio_needs_work(struct r5conf *conf, struct bio *bi,
				       int rw)
{
	struct raidkm_lost *lo = conf->lost;
	unsigned int cs = conf->chunk_sectors;
	int k = conf->raid_disks - conf->m, dd_idx;
	sector_t s = bi->bi_iter.bi_sector, e = bio_end_sector(bi), l;
	bool gating = raidkm_lost_gating(conf);
	bool restoring = raidkm_lost_restoring(conf);
	bool listed = atomic_long_read(&lo->count) != 0;
	bool small = bio_sectors(bi) < (sector_t)cs * k;

	if (rw == WRITE && READ_ONCE(lo->ro_pending))
		return true;
	if (rw == WRITE && conf->stash && READ_ONCE(conf->stash->pending))
		return true;
	if (!gating && !restoring && !(rw == WRITE && listed))
		return false;
	if ((gating && !small) || restoring) {
		u64 r0 = div_u64(div_u64(s, cs), k);
		u64 r1 = div_u64(div_u64(e - 1, cs), k), r;

		for (r = r0; r <= r1; r++)
			if ((gating && !small &&
			     raidkm_lost_row_unchecked(conf, r)) ||
			    (restoring && raidkm_lost_row_restorable(conf, r)))
				return true;
	}
	if ((gating && small) || (rw == WRITE && listed)) {
		for (l = s & ~7ULL; l < e; l += 8) {
			sector_t ms = raid5_compute_sector(conf, l, 0, &dd_idx,
							   NULL) & ~7ULL;
			u64 row = div_u64(ms, cs);
			sector_t off = ms - (sector_t)row * cs;

			if (gating && small &&
			    raidkm_lost_row_unchecked(conf, row) &&
			    !rk_lost_spans_done(conf, row, off, off + 8))
				return true;
			if (rw == WRITE && listed &&
			    (raidkm_lost_get(conf, ms, dd_idx) == RK_LOST_RESTORABLE ||
			     (raidkm_lost_get(conf, ms, dd_idx) &&
			      READ_ONCE(lo->final_pending))))
				return true;
		}
	}
	return false;
}

static int raidkm_lost_bio(struct r5conf *conf, struct bio *bi, int rw);

struct rk_lost_defer {
	struct work_struct	work;
	struct r5conf		*conf;
	struct bio		*bio;
};

/* the deferred bio: its checks here, then back into the array */
static void rk_lost_defer_fn(struct work_struct *work)
{
	struct rk_lost_defer *d = container_of(work, struct rk_lost_defer,
					       work);
	struct bio *bi = d->bio;
	unsigned int noio = memalloc_noio_save();
	int err = raidkm_lost_bio(d->conf, bi, bio_data_dir(bi));

	memalloc_noio_restore(noio);
	kfree(d);
	if (err)
		bio_io_error(bi);
	else
		submit_bio_noacct(bi);	/* the checks are done: it goes on */
}

/* 1 = @bi was handed to the worker, 0 = go on inline */
static int raidkm_lost_defer(struct r5conf *conf, struct bio *bi, int rw)
{
	struct rk_lost_defer *d;

	if ((bi->bi_opf & REQ_NOWAIT) ||
	    !raidkm_lost_bio_needs_work(conf, bi, rw))
		return 0;
	d = kmalloc(sizeof(*d), GFP_NOIO);
	if (!d)
		return 0;		/* the checks run inline */
	INIT_WORK(&d->work, rk_lost_defer_fn);
	d->conf = conf;
	d->bio = bi;
	queue_work(conf->lost->dwq, &d->work);
	return 1;
}

/*
 * Before a bio goes anywhere: check the rows it touches when they need it,
 * and fail a read of a listed block.  0, -EAGAIN (REQ_NOWAIT and a check is
 * due) or -EIO.
 */
static int raidkm_lost_bio(struct r5conf *conf, struct bio *bi, int rw)
{
	struct raidkm_lost *lo = conf->lost;
	unsigned int cs = conf->chunk_sectors;
	int k = conf->raid_disks - conf->m, dd_idx, ret;
	sector_t s = bi->bi_iter.bi_sector, e = bio_end_sector(bi), l;

	/* smaller than a row: the stripes it touches, row by row (a restore
	 * still takes the whole row, below) */
	if (raidkm_lost_gating(conf) && bio_sectors(bi) < (sector_t)cs * k) {
		u64 cur = U64_MAX;
		sector_t lo_off = 0, hi_off = 0;

		for (l = s & ~7ULL; ; l += 8) {
			sector_t ms = 0, off = 0;
			u64 row = U64_MAX;

			if (l < e) {
				ms = raid5_compute_sector(conf, l, 0, &dd_idx,
							  NULL);
				row = div_u64(ms, cs);
				off = (ms - (sector_t)row * cs) & ~7ULL;
			}
			if (row != cur && cur != U64_MAX &&
			    raidkm_lost_row_unchecked(conf, cur) &&
			    !rk_lost_spans_done(conf, cur, lo_off, hi_off)) {
				if (bi->bi_opf & REQ_NOWAIT)
					return -EAGAIN;
				if (raidkm_lost_gate_span(conf, cur, lo_off,
							  hi_off - lo_off))
					return -EIO;
			}
			if (l >= e)
				break;
			if (row != cur) {
				cur = row;
				lo_off = off;
				hi_off = off + 8;
			} else {
				lo_off = min(lo_off, off);
				hi_off = max(hi_off, off + 8);
			}
		}
	}
	if (raidkm_lost_gating(conf) || raidkm_lost_restoring(conf)) {
		bool gating = raidkm_lost_gating(conf) &&
			      bio_sectors(bi) >= (sector_t)cs * k;
		u64 r0 = div_u64(div_u64(s, cs), k);
		u64 r1 = div_u64(div_u64(e - 1, cs), k), r;

		for (r = r0; r <= r1; r++) {
			if (!(gating && raidkm_lost_row_unchecked(conf, r)) &&
			    !raidkm_lost_row_restorable(conf, r))
				continue;
			if (bi->bi_opf & REQ_NOWAIT)
				return -EAGAIN;
			ret = raidkm_lost_gate_row(conf, r);
			if (ret)
				return -EIO;
		}
	}
	/* a write to a listed block: the member's own copy of it stops being
	 * the data, so it must not be restored from it -- on disk before the
	 * write goes out */
	if (rw == WRITE && atomic_long_read(&lo->count)) {
		bool listed = false;

		for (l = s & ~7ULL; l < e && !listed; l += 8) {
			sector_t ms = raid5_compute_sector(conf, l, 0, &dd_idx,
							   NULL);

			listed = raidkm_lost_get(conf, ms & ~7ULL, dd_idx);
		}
		if (listed && (bi->bi_opf & REQ_NOWAIT))
			return -EAGAIN;	/* before anything changes */
		for (l = s & ~7ULL; listed && l < e; l += 8) {
			sector_t ms = raid5_compute_sector(conf, l, 0, &dd_idx,
							   NULL);

			raidkm_lost_make_final(conf, ms & ~7ULL, dd_idx);
		}
		/* this writer's marks, or another's for the same block: on
		 * disk before the write goes out */
		if (listed && READ_ONCE(lo->final_pending) &&
		    raidkm_lost_save_wait(conf))
			return -EIO;
	}
	/* entries found while the array was read-only are only in memory:
	 * on disk before the first write, which may make the stripe agree
	 * with what the list says not to serve */
	if (rw == WRITE && unlikely(READ_ONCE(lo->ro_pending))) {
		if (bi->bi_opf & REQ_NOWAIT)
			return -EAGAIN;
		if (raidkm_lost_save_wait(conf))
			return -EIO;
	}
	/* stash mode, started read-only: the stash puts its stripes right
	 * before the first write can change them */
	if (rw == WRITE && conf->stash &&
	    unlikely(READ_ONCE(conf->stash->pending))) {
		if (bi->bi_opf & REQ_NOWAIT)
			return -EAGAIN;
		if (raidkm_stash_start_wait(conf))
			return -EIO;
	}
	if (rw == READ && atomic_long_read(&lo->count)) {
		for (l = s & ~7ULL; l < e; l += 8) {
			sector_t ms = raid5_compute_sector(conf, l, 0, &dd_idx,
							   NULL);

			if (raidkm_lost_has(conf, ms & ~7ULL, dd_idx)) {
				atomic64_inc(&lo->eio_reads);
				return -EIO;
			}
		}
	}
	return 0;
}

#define RK_LOST_AHEAD	8	/* rows a sync pass checks side by side */

/*
 * A sync pass would check its rows one at a time; check the next few side by
 * side instead, ahead of it.  A row whose lock is taken (a reader checking
 * it, or another row on the same lock) is left to raidkm_lost_gate_row().
 */
static void raidkm_lost_gate_ahead(struct r5conf *conf, u64 r0, u64 rmax)
{
	struct raidkm_lost *lo = conf->lost;
	struct rk_lost_job *j;
	struct mutex *held[RK_LOST_AHEAD];
	int nj = 0, i;
	u64 r;

	j = kcalloc(RK_LOST_AHEAD, sizeof(*j), GFP_NOIO);
	if (!j)
		return;
	for (r = r0; r < rmax && nj < RK_LOST_AHEAD; r++) {
		struct mutex *l = &lo->vlock[r & (RK_LOST_VLOCKS - 1)];
		bool v, rs;

		if (!mutex_trylock(l))
			continue;
		v = raidkm_lost_gating(conf) && raidkm_lost_row_unchecked(conf, r);
		rs = raidkm_lost_row_restorable(conf, r);
		if (!v && !rs) {
			mutex_unlock(l);
			continue;
		}
		INIT_WORK(&j[nj].work, rk_lost_job_fn);
		init_completion(&j[nj].done);
		j[nj].conf = conf;
		j[nj].row = r;
		j[nj].verify = v;
		j[nj].restore = rs;
		held[nj] = l;
		queue_work(lo->wq, &j[nj].work);
		nj++;
	}
	for (i = 0; i < nj; i++) {
		wait_for_completion(&j[i].done);
		if (!j[i].ret && j[i].verify) {
			set_bit(j[i].row, lo->verified);
			rk_lost_spans_drop(conf, j[i].row);
			atomic64_inc(&lo->rows_verified);
		}
		mutex_unlock(held[i]);
	}
	kfree(j);
}

/* a sync pass: the rows its stripe window can reach, before it starts */
static int raidkm_lost_gate_sync(struct r5conf *conf, sector_t sector_nr,
				 sector_t max_sector)
{
	sector_t end = min_t(sector_t, max_sector, sector_nr +
			     (sector_t)RAID5_SYNC_WINDOW *
			     RAID5_STRIPE_SECTORS(conf));
	u64 r0 = div_u64(sector_nr, conf->chunk_sectors);
	u64 r1 = div_u64(end - 1, conf->chunk_sectors), r;
	int ret;

	if (READ_ONCE(conf->lost->ro_pending) && raidkm_lost_save_wait(conf))
		return -EIO;
	if (conf->stash && READ_ONCE(conf->stash->pending) &&
	    raidkm_stash_start_wait(conf))
		return -EIO;
	if (!raidkm_lost_gating(conf) && !raidkm_lost_restoring(conf))
		return 0;
	raidkm_lost_gate_ahead(conf, r0,
			min_t(u64, conf->lost->nrows,
			      div_u64(max_sector + conf->chunk_sectors - 1,
				      conf->chunk_sectors)));
	for (r = r0; r <= r1; r++) {
		if (!(raidkm_lost_gating(conf) &&
		      raidkm_lost_row_unchecked(conf, r)) &&
		    !raidkm_lost_row_restorable(conf, r))
			continue;
		ret = raidkm_lost_gate_row(conf, r);
		if (ret)
			return ret;
	}
	return 0;
}

static struct bio *raidkm_row_read(struct mddev *mddev, struct bio *raid_bio)
{
	struct r5conf *conf = mddev->private;
	sector_t sector = raid_bio->bi_iter.bi_sector;
	unsigned int chunk_sects = mddev->chunk_sectors;
	unsigned int sectors = chunk_sects - (sector & (chunk_sects - 1));
	struct bio *split;

	if (raid5_has_log(conf) || raid5_has_ppl(conf) ||
	    mddev->degraded > conf->m ||
	    conf->raid_disks > RAIDKM_MAX_STRIPE_DISKS)
		return raid_bio;
	if (conf->dcl && !raidkm_row_dcl_steady(conf))
		return raid_bio;

	/* a span with a missing chunk reads its row once, not twice */
	if (sectors < bio_sectors(raid_bio) &&
	    raidkm_row_dread_wide(mddev, raid_bio))
		return NULL;

	if (sectors < bio_sectors(raid_bio)) {
		split = bio_split(raid_bio, sectors, GFP_NOIO, &conf->bio_split);
		bio_chain(split, raid_bio);
		submit_bio_noacct(raid_bio);
		raid_bio = split;
	}

	/*
	 * The bypass is only safe on a csum array for a whole-block bio: that
	 * is the gate raid5_make_request() puts on the healthy-path bypass,
	 * because raidkm_csum_verify_abio() can only check whole blocks --
	 * a sub-block read would complete UNVERIFIED, and a straddling one
	 * would compare a window against the wrong block's CRC and fail every
	 * time.  raidkm_row_dread_one() below needs no such gate: it rounds
	 * its own span out to whole blocks and verifies that, not the bio.
	 */
	if ((!conf->csum || raidkm_csum_bio_verifiable(conf, raid_bio)) &&
	    raid5_read_one_chunk(mddev, raid_bio)) {
		atomic64_inc(&conf->row_dread_bypass);
		return NULL;
	}
	if (raidkm_row_dread_one(mddev, raid_bio))
		return NULL;
	atomic64_inc(&conf->row_dread_declined);
	return raid_bio;
}

/* __get_priority_stripe - get the next stripe to process
 *
 * Full stripe writes are allowed to pass preread active stripes up until
 * the bypass_threshold is exceeded.  In general the bypass_count
 * increments when the handle_list is handled before the hold_list; however, it
 * will not be incremented when STRIPE_IO_STARTED is sampled set signifying a
 * stripe with in flight i/o.  The bypass_count will be reset when the
 * head of the hold_list has changed, i.e. the head was promoted to the
 * handle_list.
 */
static struct stripe_head *__get_priority_stripe(struct r5conf *conf, int group)
	__must_hold(&conf->device_lock)
{
	struct stripe_head *sh, *tmp;
	struct list_head *handle_list = NULL;
	struct r5worker_group *wg;
	bool second_try = !r5c_is_writeback(conf->log) &&
		!r5l_log_disk_error(conf);
	bool try_loprio = test_bit(R5C_LOG_TIGHT, &conf->cache_state) ||
		r5l_log_disk_error(conf);

again:
	wg = NULL;
	sh = NULL;
	if (conf->worker_cnt_per_group == 0) {
		handle_list = try_loprio ? &conf->loprio_list :
					&conf->handle_list;
	} else if (group != ANY_GROUP) {
		handle_list = try_loprio ? &conf->worker_groups[group].loprio_list :
				&conf->worker_groups[group].handle_list;
		wg = &conf->worker_groups[group];
	} else {
		int i;
		for (i = 0; i < conf->group_cnt; i++) {
			handle_list = try_loprio ? &conf->worker_groups[i].loprio_list :
				&conf->worker_groups[i].handle_list;
			wg = &conf->worker_groups[i];
			if (!list_empty(handle_list))
				break;
		}
	}

	pr_debug("%s: handle: %s hold: %s full_writes: %d bypass_count: %d\n",
		  __func__,
		  list_empty(handle_list) ? "empty" : "busy",
		  list_empty(&conf->hold_list) ? "empty" : "busy",
		  atomic_read(&conf->pending_full_writes), conf->bypass_count);

	if (!list_empty(handle_list)) {
		sh = list_entry(handle_list->next, typeof(*sh), lru);

		if (list_empty(&conf->hold_list))
			conf->bypass_count = 0;
		else if (!test_bit(STRIPE_IO_STARTED, &sh->state)) {
			if (conf->hold_list.next == conf->last_hold)
				conf->bypass_count++;
			else {
				conf->last_hold = conf->hold_list.next;
				conf->bypass_count -= conf->bypass_threshold;
				if (conf->bypass_count < 0)
					conf->bypass_count = 0;
			}
		}
	} else if (!list_empty(&conf->hold_list) &&
		   ((conf->bypass_threshold &&
		     conf->bypass_count > conf->bypass_threshold) ||
		    atomic_read(&conf->pending_full_writes) == 0)) {

		list_for_each_entry(tmp, &conf->hold_list,  lru) {
			if (conf->worker_cnt_per_group == 0 ||
			    group == ANY_GROUP ||
			    !cpu_online(tmp->cpu) ||
			    cpu_to_group(tmp->cpu) == group) {
				sh = tmp;
				break;
			}
		}

		if (sh) {
			conf->bypass_count -= conf->bypass_threshold;
			if (conf->bypass_count < 0)
				conf->bypass_count = 0;
		}
		wg = NULL;
	}

	if (!sh) {
		if (second_try)
			return NULL;
		second_try = true;
		try_loprio = !try_loprio;
		goto again;
	}

	if (wg) {
		wg->stripes_cnt--;
		sh->group = NULL;
	}
	list_del_init(&sh->lru);
	BUG_ON(atomic_inc_return(&sh->count) != 1);
	return sh;
}

struct raid5_plug_cb {
	struct blk_plug_cb	cb;
	struct list_head	list;
};

static void raid5_unplug(struct blk_plug_cb *blk_cb, bool from_schedule)
{
	struct raid5_plug_cb *cb = container_of(
		blk_cb, struct raid5_plug_cb, cb);
	struct stripe_head *sh;
	struct mddev *mddev = cb->cb.data;
	int cnt = 0;

	if (cb->list.next && !list_empty(&cb->list)) {
		while (!list_empty(&cb->list)) {
			sh = list_first_entry(&cb->list, struct stripe_head, lru);
			list_del_init(&sh->lru);
			/*
			 * avoid race release_stripe_plug() sees
			 * STRIPE_ON_UNPLUG_LIST clear but the stripe
			 * is still in our list
			 */
			smp_mb__before_atomic();
			clear_bit(STRIPE_ON_UNPLUG_LIST, &sh->state);
			/*
			 * Release through the lockless released_stripes llist
			 * (raid5_release_stripe) rather than taking the global
			 * conf->device_lock here.  With many concurrent plugging
			 * submitters, the per-unplug device_lock acquisition is
			 * the dominant contention point (perf: raid5_unplug ->
			 * _raw_spin_unlock_irq ~14% of CPU at 16-disk width).
			 * The llist coalesces every submitter's releases into a
			 * few batched, device_lock-held drains performed by
			 * raid5d and the worker threads (release_stripe_list),
			 * which take the lock far less often and in larger
			 * batches.  do_release_stripe()'s inactive stripes land
			 * on the drainer's temp_inactive_list, so cb's own
			 * temp_inactive_list is no longer needed here.
			 *
			 * STRIPE_ON_RELEASE_LIST could be set here. In that
			 * case, the count is always > 1 here.
			 */
			raid5_release_stripe(sh);
			cnt++;
		}
	}
	if (!mddev_is_dm(mddev))
		trace_block_unplug(mddev->gendisk->queue, cnt, !from_schedule);
	kfree(cb);
}

static void release_stripe_plug(struct mddev *mddev,
				struct stripe_head *sh)
{
	struct blk_plug_cb *blk_cb = blk_check_plugged(
		raid5_unplug, mddev,
		sizeof(struct raid5_plug_cb));
	struct raid5_plug_cb *cb;

	if (!blk_cb) {
		raid5_release_stripe(sh);
		return;
	}

	cb = container_of(blk_cb, struct raid5_plug_cb, cb);

	if (cb->list.next == NULL)
		INIT_LIST_HEAD(&cb->list);

	if (!test_and_set_bit(STRIPE_ON_UNPLUG_LIST, &sh->state))
		list_add_tail(&sh->lru, &cb->list);
	else
		raid5_release_stripe(sh);
}

/*
 * make_discard_request(): attach discard @bi to the stripe at member sector
 * @sector of declustered group @grp (0 on a classic array), once nothing
 * else is in its way.  @disc_on: native CRCs with a raidkm_csum_disc range,
 * which also waits for a write in flight.
 */
static void raidkm_discard_stripe(struct r5conf *conf, struct bio *bi,
				  sector_t logical_sector, int grp,
				  struct raidkm_csum_disc *disc)
{
	struct mddev *mddev = conf->mddev;
	struct stripe_head *sh;
	int d;

again:
	/* the empty slots of racing writes on disk first (raidkm_csum_disc);
	 * every retry below comes back here, after the write it waited for */
	if (disc)
		raidkm_csum_wait_clears(conf->csum);
	sh = raid5_get_active_stripe(conf, NULL, logical_sector,
				     grp, 0);
	set_bit(R5_Overlap, &sh->dev[sh->pd_idx].flags);
	if (test_bit(STRIPE_SYNCING, &sh->state)) {
		raid5_release_stripe(sh);
		wait_on_bit(&sh->dev[sh->pd_idx].flags, R5_Overlap,
			    TASK_UNINTERRUPTIBLE);
		goto again;
	}
	clear_bit(R5_Overlap, &sh->dev[sh->pd_idx].flags);
	spin_lock_irq(&sh->stripe_lock);
	/*
	 * Still in a write batch: handle_stripe_clean_event() returns the
	 * batch's writes (written, and the Overlap wake-up the test below
	 * waits for) before it breaks the batch, so the stripe can look idle
	 * here with batch_head still set.  A discard attached then makes a
	 * batch head with STRIPE_DISCARD, which break_stripe_batch_list()
	 * spreads over the members: init_stripe() found towrite set and
	 * handle_stripe() hit its parity BUG_ON (found 11-05, rowmap T18).
	 * break_stripe_batch_list() clears batch_head under stripe_lock and
	 * then wakes R5_Overlap on every dev: set under the lock, the bit is
	 * seen.  The timeout is the same backstop as below.
	 */
	if (sh->batch_head) {
		set_bit(R5_Overlap, &sh->dev[sh->pd_idx].flags);
		spin_unlock_irq(&sh->stripe_lock);
		raid5_release_stripe(sh);
		wait_on_bit_timeout(&sh->dev[sh->pd_idx].flags, R5_Overlap,
				    TASK_UNINTERRUPTIBLE, HZ);
		goto again;
	}
	/* the last discard of this stripe is still on it, or done and the
	 * stripe out of the hash (stripe_bio_overlaps, raidkm_stripe_gone):
	 * attached to either, this one would go on unhashed beside the
	 * sector's next stripe */
	if (raidkm_stripe_gone(sh)) {
		spin_unlock_irq(&sh->stripe_lock);
		raid5_release_stripe(sh);
		goto again;
	}
	if (test_bit(STRIPE_DISCARD, &sh->state)) {
		set_bit(R5_Overlap, &sh->dev[sh->pd_idx].flags);
		spin_unlock_irq(&sh->stripe_lock);
		raid5_release_stripe(sh);
		wait_on_bit_timeout(&sh->dev[sh->pd_idx].flags, R5_Overlap,
				    TASK_UNINTERRUPTIBLE, HZ);
		goto again;
	}
	for (d = 0; d < sh->disks; d++) {
		if (is_parity_disk(sh, d))
			continue;
		/* a row rebuild owns this chunk: discarding the
		 * survivors under its reads would leave the member it
		 * rebuilds holding decoded stale data.  Same bounce
		 * the normal write path takes. */
		if (sh->dev[d].towrite || sh->dev[d].toread ||
		    test_bit(STRIPE_ROW_SYNC, &sh->state)) {
			set_bit(R5_Overlap, &sh->dev[d].flags);
			spin_unlock_irq(&sh->stripe_lock);
			raid5_release_stripe(sh);
			wait_on_bit(&sh->dev[d].flags, R5_Overlap,
				    TASK_UNINTERRUPTIBLE);
			goto again;
		}
		/* With native CRCs also a write still in flight
		 * (written): it may store its CRC after the drop, which
		 * is only safe while this stripe is ahead of disc->cur
		 * (raidkm_csum_disc).  handle_stripe_clean_event() and
		 * handle_failed_stripe() clear written without
		 * stripe_lock and then test-and-clear R5_Overlap (fully
		 * ordered), so the bit goes up before written is looked
		 * at: either the test sees the clear or the clear sees
		 * the bit and wakes us.  The timeout is a backstop for
		 * any other path that returns a write. */
		if (disc) {
			set_bit(R5_Overlap, &sh->dev[d].flags);
			smp_mb__after_atomic();
			if (READ_ONCE(sh->dev[d].written)) {
				spin_unlock_irq(&sh->stripe_lock);
				raid5_release_stripe(sh);
				wait_on_bit_timeout(&sh->dev[d].flags,
					R5_Overlap, TASK_UNINTERRUPTIBLE, HZ);
				goto again;
			}
			/* others may wait on the bit too */
			clear_and_wake_up_bit(R5_Overlap, &sh->dev[d].flags);
		}
	}
	/*
	 * A write that ran into the range parked its PCLEAR after the wait at
	 * the top (in ops_run_io, or the row layer's go, both before its
	 * member writes), possibly while we slept in raid5_get_active_stripe:
	 * the empty slot must be on disk before the trim.  The write's
	 * written (or row lock) is gone, which we saw above, so its PCLEAR is
	 * counted by now.
	 */
	if (disc) {
		smp_rmb();	/* written, then nr_clear */
		if (atomic_read(&conf->csum->nr_clear)) {
			spin_unlock_irq(&sh->stripe_lock);
			raid5_release_stripe(sh);
			goto again;
		}
	}
	set_bit(STRIPE_DISCARD, &sh->state);
	sh->overwrite_disks = 0;
	for (d = 0; d < sh->disks; d++) {
		if (is_parity_disk(sh, d))
			continue;
		sh->dev[d].towrite = bi;
		set_bit(R5_OVERWRITE, &sh->dev[d].flags);
		bio_inc_remaining(bi);
		md_write_inc(mddev, bi);
		sh->overwrite_disks++;
	}
	spin_unlock_irq(&sh->stripe_lock);
	if (disc)
		raidkm_csum_disc_attached(conf, disc, sh);
	if (conf->mddev->bitmap) {
#ifndef RAIDKM_MD_COUNTS_BITMAP	/* else md core counted the discard */
		for (d = 0; d < sh->overwrite_disks; d++)
			raidkm_bitmap_startwrite(mddev, sh->sector,
				RAID5_STRIPE_SECTORS(conf));
#endif
		sh->bm_seq = conf->seq_flush + 1;
		set_bit(STRIPE_BIT_DELAY, &sh->state);
	}

	set_bit(STRIPE_HANDLE, &sh->state);
	clear_bit(STRIPE_DELAYED, &sh->state);
	if (!test_and_set_bit(STRIPE_PREREAD_ACTIVE, &sh->state))
		atomic_inc(&conf->preread_active_stripes);
	release_stripe_plug(mddev, sh);
}

/* declustered: a population or copy-back is moving a spare redirect */
static bool raidkm_dcl_reb_transient(struct r5conf *conf)
{
	int nreb = smp_load_acquire(&conf->nreb), i;

	for (i = 0; i < nreb; i++)
		switch (READ_ONCE(conf->reb[i].state)) {
		case RKDCL_ASSIGN_POPULATING:
		case RKDCL_ASSIGN_COPYING:
			return true;
		default:
			break;
		}
	return false;
}

static void make_discard_request(struct mddev *mddev, struct bio *bi)
{
	struct r5conf *conf = mddev->private;
	sector_t logical_sector, last_sector;
	sector_t first_stripe, last_stripe;
	struct bvec_iter bi_iter;
	struct bio *orig_bi = bi;
	struct raidkm_csum_disc *disc = NULL;
	bool pass_down, mark_u;
	int stripe_sectors, ngroups, grp;

	/*
	 * We need to handle this when io_uring supports discard/trim.  The bio
	 * is ended on either way out: the caller does not end it, and one left
	 * hanging pins the array (active_io) as well as its submitter.
	 */
	if (WARN_ON_ONCE(bi->bi_opf & REQ_NOWAIT)) {
		bio_wouldblock_error(bi);
		return;
	}

	if (mddev->reshape_position != MaxSector) {
		/* Skip discard while reshape is happening: it is only a hint */
		bio_endio(bi);
		return;
	}

	/* a "stripe" here is a device row: one chunk of every member, its
	 * data columns all of the array's sectors in it (declustered: ngroups
	 * groups of k, each its own stripe_head at the same sh->sector) */
	ngroups = conf->dcl ? conf->dcl->ngroups : 1;
	stripe_sectors = conf->dcl ? raidkm_row_data_sectors(conf) :
		conf->chunk_sectors * (conf->raid_disks - conf->max_degraded);
	first_stripe = DIV_ROUND_UP_SECTOR_T(bi->bi_iter.bi_sector,
					     stripe_sectors);
	last_stripe = bio_end_sector(bi);
	sector_div(last_stripe, stripe_sectors);

	if (first_stripe >= last_stripe) {
		bio_endio(bi);
		return;
	}

	/* row map: whole rows discarded are U (content undefined; below, once
	 * their CRCs are off the disk), and the members see the discard only
	 * when they can take one */
	mark_u = !!conf->rowmap;
	pass_down = !conf->rowmap || conf->rowmap->member_discard;
	if (mark_u && conf->csum && csum_test_u_first) {
		raidkm_rowmap_note_discard(conf, first_stripe, last_stripe);
		mark_u = false;
	}

	/*
	 * Declustered: a spare column holds data only while a rebuild has
	 * redirected a group column into it, and the redirect moves while a
	 * population or copy-back runs (raidkm_dcl_redirect()).  A discard
	 * goes through the write map like a write (ops_run_io), so it is
	 * right in the steady states; not while one of those runs, nor any
	 * other sync (as the CRC drop below).  The test is a caution, not a
	 * lock: one that starts after it meets the discard stripe by stripe
	 * (the stripe or row lock orders them) and the discard trims every
	 * column of a stripe, the redirected one on the spare, as a full-stripe
	 * write writes them -- which the population design allows at any time.
	 */
	if (pass_down && conf->dcl &&
	    (test_bit(MD_RECOVERY_RUNNING, &mddev->recovery) ||
	     raidkm_dcl_reb_transient(conf)))
		pass_down = false;

	/*
	 * Native checksums: the CRCs of the rows go first, on disk, before
	 * the members trim them and before the rows are U.  A resync after a
	 * crash skips U rows, and the region is written back lazily: a row
	 * whose U reached the disk ahead of the drop kept the CRC of an older
	 * write over newer data, which the next check or read failed (found
	 * 11-05 by the power-cut suite, rm-d: the map page went out for
	 * another row's U -> N while the drop was still to come).  So with
	 * the row map they are dropped even when the members take no
	 * discard, and rows whose CRCs could not be dropped stay as they are.
	 *
	 * No trim while a sync, rebuild or check runs: one already in these
	 * rows stores their CRCs again (rederive, a repaired parity, a rebuilt
	 * chunk) while it holds their stripes, which can be after the drop --
	 * the loop below only waits for it to let go.  One that starts after
	 * the test stores into the range registered below (an empty slot,
	 * raidkm_csum_disc) or before it (cleared by the drop).  The drop and
	 * the U still happen: a CRC stored again over untrimmed data is right.
	 * The discard is a hint: the members just do not get it, and when
	 * the drop fails, nor the map.
	 */
	if (conf->csum && pass_down &&
	    test_bit(MD_RECOVERY_RUNNING, &mddev->recovery))
		pass_down = false;
	if (conf->csum && (pass_down || mark_u)) {
		if (!csum_test_no_discard_drop) {
			/* a write in these rows from here until the discard
			 * reaches its stripe stores no CRC (raidkm_csum_disc) */
			unsigned long nb = conf->chunk_sectors >>
					   RAID5_STRIPE_SHIFT(conf);

			/* the range only where the members trim: with
			 * nothing trimmed, a CRC stored after the drop is
			 * right and stays (else the block goes unverified
			 * until it is written again) */
			if (pass_down) {
				disc = raidkm_csum_disc_add(conf,
							    first_stripe * nb,
							    last_stripe * nb);
				if (!disc)
					pass_down = false;
			}
			if ((pass_down || mark_u) &&
			    !raidkm_csum_drop_rows(conf, first_stripe,
						   last_stripe))
				pass_down = mark_u = false;
		}
	}
	if (mark_u)
		raidkm_rowmap_note_discard(conf, first_stripe, last_stripe);
	if (!pass_down) {
		if (disc)
			raidkm_csum_disc_del(conf->csum, disc);
		bio_endio(bi);
		return;
	}

	/*
	 * Account the full stripes the discard covers -- and with that, where
	 * md core counts writes in the bitmap, count them there (md_clone_bio).
	 * The iterator goes back to the whole request for its completion.  As
	 * upstream 74ddbf98e2db ("md/raid5: account discard IO").
	 */
	bi_iter = bi->bi_iter;
	bi->bi_iter.bi_sector = first_stripe * stripe_sectors;
	bi->bi_iter.bi_size = ((last_stripe - first_stripe) *
			       stripe_sectors) << 9;
	md_account_bio(mddev, &bi);
	orig_bi->bi_iter = bi_iter;
	bi->bi_iter = bi_iter;
	bi->bi_next = NULL;

	logical_sector = first_stripe * conf->chunk_sectors;
	last_sector = last_stripe * conf->chunk_sectors;

	for (; logical_sector < last_sector;
	     logical_sector += RAID5_STRIPE_SECTORS(conf)) {
		for (grp = 0; grp < ngroups; grp++)
			raidkm_discard_stripe(conf, bi, logical_sector, grp,
					      disc);
		/* attached in every group: a write of these blocks now
		 * waits for the discard, and its CRC is the one to keep */
		if (disc)
			raidkm_csum_disc_advance(disc,
				(logical_sector >> RAID5_STRIPE_SHIFT(conf)) + 1);
	}

	if (disc)
		raidkm_csum_disc_del(conf->csum, disc);
	bio_endio(bi);
}

static bool ahead_of_reshape(struct mddev *mddev, sector_t sector,
			     sector_t reshape_sector)
{
	return mddev->reshape_backwards ? sector < reshape_sector :
					  sector >= reshape_sector;
}

static bool range_ahead_of_reshape(struct mddev *mddev, sector_t min,
				   sector_t max, sector_t reshape_sector)
{
	return mddev->reshape_backwards ? max < reshape_sector :
					  min >= reshape_sector;
}

static bool stripe_ahead_of_reshape(struct mddev *mddev, struct r5conf *conf,
				    struct stripe_head *sh)
{
	sector_t max_sector = 0, min_sector = MaxSector;
	bool ret = false;
	int dd_idx;

	for (dd_idx = 0; dd_idx < sh->disks; dd_idx++) {
		if (is_parity_disk(sh, dd_idx))
			continue;

		min_sector = min(min_sector, sh->dev[dd_idx].sector);
		max_sector = max(max_sector, sh->dev[dd_idx].sector);
	}

	spin_lock_irq(&conf->device_lock);

	if (!range_ahead_of_reshape(mddev, min_sector, max_sector,
				     conf->reshape_progress))
		/* mismatch, need to try again */
		ret = true;

	spin_unlock_irq(&conf->device_lock);

	return ret;
}

/*
 * What the stripe looked like when the write bounced off it.  Taken before the
 * caller drops its reference, because after that the stripe can be freed
 * (drop_one_stripe() from the shrinker, or a smaller stripe_cache_size) and
 * reading it would be a use-after-free.
 */
struct raidkm_overlap_snap {
	sector_t	sector;
	unsigned long	state;
	unsigned long	dev_flags;
	int		count;
	int		dd_idx;
	bool		towrite, toread, written, batch;
};

/*
 * Wait for R5_Overlap to clear, and say so when it takes long.  Every stack of
 * a writer stuck here looks the same, so the report carries what a stack
 * cannot: what the stripe it waits for was doing when this write bounced.
 */
static void raidkm_wait_overlap(struct r5conf *conf, struct r5dev *dev,
				const struct raidkm_overlap_snap *snap,
				struct bio *bi)
{
	unsigned long secs = min_t(unsigned long,
				   READ_ONCE(overlap_warn_secs), 3600);
	unsigned long waited = 0;

	if (!secs) {
		wait_on_bit(&dev->flags, R5_Overlap, TASK_UNINTERRUPTIBLE);
		return;
	}
	while (wait_on_bit_timeout(&dev->flags, R5_Overlap,
				   TASK_UNINTERRUPTIBLE, secs * HZ)) {
		waited += secs;
		if (waited == secs)
			atomic64_inc(&conf->overlap_slow);
		pr_warn_ratelimited("md/raid:%s: write to sector %llu has waited %lus on R5_Overlap: when it bounced, stripe %llu state %#lx count %d dev[%d] flags %#lx towrite %d toread %d written %d batch %d; now preread_active %d delayed_list %s, parked %lld aged %lld regrant %lld\n",
				    mdname(conf->mddev),
				    (unsigned long long)bi->bi_iter.bi_sector,
				    waited,
				    (unsigned long long)snap->sector, snap->state,
				    snap->count, snap->dd_idx, snap->dev_flags,
				    snap->towrite, snap->toread, snap->written,
				    snap->batch,
				    atomic_read(&conf->preread_active_stripes),
				    list_empty_careful(&conf->delayed_list) ?
					"empty" : "NOT empty",
				    (long long)atomic64_read(&conf->delayed_parked),
				    (long long)atomic64_read(&conf->delayed_aged),
				    (long long)atomic64_read(&conf->sync_token_regrant));
	}
}

static int add_all_stripe_bios(struct r5conf *conf,
		struct stripe_request_ctx *ctx, struct stripe_head *sh,
		struct bio *bi, int forwrite, int previous)
{
	int dd_idx, nfirst = 0;

	spin_lock_irq(&sh->stripe_lock);

	/* the discard's clean event took it out of the hash: get the
	 * sector's stripe again (a new one) */
	if (raidkm_stripe_gone(sh)) {
		spin_unlock_irq(&sh->stripe_lock);
		raid5_release_stripe(sh);
		return 0;
	}

	for (dd_idx = 0; dd_idx < sh->disks; dd_idx++) {
		struct r5dev *dev = &sh->dev[dd_idx];

		if (is_parity_disk(sh, dd_idx))
			continue;

		if (dev->sector < ctx->first_sector ||
		    dev->sector >= ctx->last_sector)
			continue;

		if (stripe_bio_overlaps(sh, bi, dd_idx, forwrite)) {
			struct raidkm_overlap_snap snap = {
				.sector = sh->sector, .state = sh->state,
				.dev_flags = dev->flags,
				.count = atomic_read(&sh->count),
				.dd_idx = dd_idx,
				.towrite = dev->towrite != NULL,
				.toread = dev->toread != NULL,
				.written = dev->written != NULL,
				.batch = sh->batch_head != NULL,
			};

			set_bit(R5_Overlap, &dev->flags);
			spin_unlock_irq(&sh->stripe_lock);
			raid5_release_stripe(sh);
			/* release batch_last before wait to avoid risk of deadlock */
			if (ctx->batch_last) {
				raid5_release_stripe(ctx->batch_last);
				ctx->batch_last = NULL;
			}
			md_wakeup_thread(conf->mddev->thread);
			raidkm_wait_overlap(conf, dev, &snap, bi);
			return 0;
		}
	}

	for (dd_idx = 0; dd_idx < sh->disks; dd_idx++) {
		struct r5dev *dev = &sh->dev[dd_idx];

		if (is_parity_disk(sh, dd_idx))
			continue;

		if (dev->sector < ctx->first_sector ||
		    dev->sector >= ctx->last_sector)
			continue;

		nfirst += __add_stripe_bio(sh, bi, dd_idx, forwrite, previous);
		clear_bit((dev->sector - ctx->first_sector) >>
			  RAID5_STRIPE_SHIFT(conf), ctx->sectors_to_do);
	}
	/* every device linked: only now may the lock drop */
	raidkm_stripe_bitmap_start(conf, sh, nfirst);
	/* the row map's change for this row is on disk first, as the bits */
	if (forwrite && conf->rowmap)
		raidkm_rowmap_stripe_start(conf, sh);

	spin_unlock_irq(&sh->stripe_lock);
	return 1;
}

enum reshape_loc {
	LOC_NO_RESHAPE,
	LOC_AHEAD_OF_RESHAPE,
	LOC_INSIDE_RESHAPE,
	LOC_BEHIND_RESHAPE,
};

static enum reshape_loc get_reshape_loc(struct mddev *mddev,
		struct r5conf *conf, sector_t logical_sector)
{
	sector_t reshape_progress, reshape_safe;
	/*
	 * Spinlock is needed as reshape_progress may be
	 * 64bit on a 32bit platform, and so it might be
	 * possible to see a half-updated value
	 * Of course reshape_progress could change after
	 * the lock is dropped, so once we get a reference
	 * to the stripe that we think it is, we will have
	 * to check again.
	 */
	spin_lock_irq(&conf->device_lock);
	reshape_progress = conf->reshape_progress;
	reshape_safe = conf->reshape_safe;
	spin_unlock_irq(&conf->device_lock);
	if (reshape_progress == MaxSector)
		return LOC_NO_RESHAPE;
	if (ahead_of_reshape(mddev, logical_sector, reshape_progress))
		return LOC_AHEAD_OF_RESHAPE;
	if (ahead_of_reshape(mddev, logical_sector, reshape_safe))
		return LOC_INSIDE_RESHAPE;
	return LOC_BEHIND_RESHAPE;
}

static enum stripe_result make_stripe_request(struct mddev *mddev,
		struct r5conf *conf, struct stripe_request_ctx *ctx,
		sector_t logical_sector, struct bio *bi)
{
	const int rw = bio_data_dir(bi);
	enum stripe_result ret;
	struct stripe_head *sh;
	sector_t new_sector;
	int previous = 0, flags = 0;
	int seq, dd_idx;

	seq = read_seqcount_begin(&conf->gen_lock);

	if (unlikely(conf->reshape_progress != MaxSector)) {
		enum reshape_loc loc = get_reshape_loc(mddev, conf,
						       logical_sector);
		if (loc == LOC_INSIDE_RESHAPE) {
			ret = STRIPE_SCHEDULE_AND_RETRY;
			goto out;
		}
		if (loc == LOC_AHEAD_OF_RESHAPE) {
			/*
			 * The un-migrated region of a dcl g-changing reshape
			 * (add-parity / add-data) is served ONLINE by
			 * previous-geometry stripes: init_stripe /
			 * stripe_set_idx build the stripe at the OLD group
			 * width and every accessor keys the geometry off
			 * sh->disks (raidkm_sh_dcl_prev) — the dcl analogue
			 * of the classic previous==1 path.  NATIVE-CSUM
			 * arrays take it too (design §7c): every stripe-path
			 * CRC store/verify keys the physical disk via the
			 * sh-keyed raidkm_sh_pdisk map, so an old-geometry
			 * stripe reads and writes its CRCs at exactly the
			 * old physical cells; the band's post-COMMIT re-key
			 * only touches the claimed (quiesce-drained) row's
			 * keys, which ahead I/O can never share (ahead ⇒
			 * old_row strictly beyond the frontier).
			 */
			previous = 1;
		}
	}

	new_sector = raid5_compute_sector(conf, logical_sector, previous,
					  &dd_idx, NULL);
	pr_debug("raid456: %s, sector %llu logical %llu\n", __func__,
		 new_sector, logical_sector);

	if (previous)
		flags |= R5_GAS_PREVIOUS;
	if (bi->bi_opf & REQ_RAHEAD)
		flags |= R5_GAS_NOBLOCK;
	sh = raid5_get_active_stripe(conf, ctx, new_sector,
				     raidkm_dcl_group_of(conf, logical_sector,
							 previous),
				     flags);
	if (unlikely(!sh)) {
		/* cannot get stripe, just give-up */
		bi->bi_status = BLK_STS_IOERR;
		return STRIPE_FAIL;
	}

	if (unlikely(previous) &&
	    stripe_ahead_of_reshape(mddev, conf, sh)) {
		/*
		 * Expansion moved on while waiting for a stripe.
		 * Expansion could still move past after this
		 * test, but as we are holding a reference to
		 * 'sh', we know that if that happens,
		 *  STRIPE_EXPANDING will get set and the expansion
		 * won't proceed until we finish with the stripe.
		 */
		ret = STRIPE_SCHEDULE_AND_RETRY;
		goto out_release;
	}

	if (read_seqcount_retry(&conf->gen_lock, seq)) {
		/* Might have got the wrong stripe_head by accident */
		ret = STRIPE_RETRY;
		goto out_release;
	}

	if (test_bit(STRIPE_EXPANDING, &sh->state)) {
		md_wakeup_thread(mddev->thread);
		ret = STRIPE_SCHEDULE_AND_RETRY;
		goto out_release;
	}

	if (!add_all_stripe_bios(conf, ctx, sh, bi, rw, previous)) {
		ret = STRIPE_RETRY;
		goto out;
	}

	if (stripe_can_batch(sh)) {
		stripe_add_to_batch_list(conf, sh, ctx->batch_last);
		if (ctx->batch_last)
			raid5_release_stripe(ctx->batch_last);
		atomic_inc(&sh->count);
		ctx->batch_last = sh;
	}

	if (ctx->do_flush) {
		set_bit(STRIPE_R5C_PREFLUSH, &sh->state);
		/* we only need flush for one stripe */
		ctx->do_flush = false;
	}

	set_bit(STRIPE_HANDLE, &sh->state);
	clear_bit(STRIPE_DELAYED, &sh->state);
	if ((!sh->batch_head || sh == sh->batch_head) &&
	    (bi->bi_opf & REQ_SYNC) &&
	    !test_and_set_bit(STRIPE_PREREAD_ACTIVE, &sh->state))
		atomic_inc(&conf->preread_active_stripes);

	release_stripe_plug(mddev, sh);
	return STRIPE_SUCCESS;

out_release:
	raid5_release_stripe(sh);
out:
	if (ret == STRIPE_SCHEDULE_AND_RETRY && reshape_interrupted(mddev)) {
#ifdef RAIDKM_MD_DM_SUSPENDING
		/*
		 * dm-raid sets MD_DM_SUSPENDING in presuspend: only then is a
		 * bio handed back (dm requeues it); otherwise it waits for the
		 * reshape, as stock RHEL 10.3 raid5 does.
		 */
		if (!mddev_is_dm(mddev) ||
		    test_bit(MD_DM_SUSPENDING, &mddev->flags)) {
			bi->bi_status = BLK_STS_RESOURCE;
			ret = STRIPE_WAIT_RESHAPE;
		}
#else
		bi->bi_status = BLK_STS_RESOURCE;
		ret = STRIPE_WAIT_RESHAPE;
#endif
		pr_err_ratelimited("dm-raid456: io across reshape position while reshape can't make progress");
	}
	return ret;
}

/*
 * If the bio covers multiple data disks, find sector within the bio that has
 * the lowest chunk offset in the first chunk.
 */
static sector_t raid5_bio_lowest_chunk_sector(struct r5conf *conf,
					      struct bio *bi)
{
	unsigned int sectors_per_chunk = conf->chunk_sectors;
	int raid_disks = conf->raid_disks;
	int dd_idx;
	struct stripe_head sh;
	unsigned int chunk_offset;
	sector_t r_sector = bi->bi_iter.bi_sector & ~((sector_t)RAID5_STRIPE_SECTORS(conf)-1);
	sector_t sector;

	/* We pass in fake stripe_head to get back parity disk numbers */
	sector = raid5_compute_sector(conf, r_sector, 0, &dd_idx, &sh);
	chunk_offset = sector_div(sector, sectors_per_chunk);
	if (sectors_per_chunk - chunk_offset >= bio_sectors(bi))
		return r_sector;
	/*
	 * Bio crosses to the next data disk. Check whether it's in the same
	 * chunk.
	 */
	dd_idx++;
	/* `sh` here is a fake stripe_head filled by raid5_compute_sector to
	 * report pd_idx/qd_idx only — raid_conf is NOT set, so don't call
	 * is_parity_disk() which would deref it.  Inline the parity check. */
	if (is_raidkm(conf)) {
		while (dd_idx >= sh.pd_idx && dd_idx <= sh.qd_idx)
			dd_idx++;
	} else {
		while (dd_idx == sh.pd_idx || dd_idx == sh.qd_idx)
			dd_idx++;
	}
	if (dd_idx >= raid_disks)
		return r_sector;
	return r_sector + sectors_per_chunk - chunk_offset;
}

#ifdef RAIDKM_MD_COUNTS_BITMAP
/* the member sector where the chunk row holding array sector @logical starts */
static sector_t raidkm_bitmap_row(struct r5conf *conf, sector_t logical,
				  int previous)
{
	unsigned int cs = previous ? conf->prev_chunk_sectors :
				     conf->chunk_sectors;
	sector_t m;
	int dd_idx;

	if (conf->dcl) {
		/* the map asked for, not the one the frontier picks now */
		struct dcl_geom *ge = previous ? READ_ONCE(conf->prev_dcl) :
						 conf->dcl;
		struct dcl_addr a;

		if (!ge)
			ge = conf->dcl;
		m = logical;
		sector_div(m, cs);
		dcl_forward(ge, m, &a);
		return a.row * cs;
	}
	m = raid5_compute_sector(conf, logical, previous, &dd_idx, NULL);
	return round_down(m, cs);
}

/*
 * pers->bitmap_sector: the member sectors the write-intent bitmap counts
 * for the array write [*offset, *offset + *sectors).  md core counts each
 * write bio once over this range when it arrives (md_clone_bio) and ends
 * the count when the bio completes (md_end_clone_io) -- or is handed back
 * for a retry (md_free_cloned_bio; on RHEL 10.3 md_end_clone_io again, with
 * a completion in bi_private) -- with the range it stored, so the two
 * always match; the stripe path and the row path keep no count of their own,
 * as upstream raid5 since cd5fc6533818.  The 6.12 stable kernels do this
 * only for a personality that sets this hook; RHEL 10.2 does it for all.
 *
 * The range is whole chunk rows: every member row a chunk of the write
 * lands in.  Logical chunks fill rows in order in every raidkm layout --
 * chunk / k in the classic ones, chunk / (ngroups * k) declustered
 * (dcl_forward) -- so under one map the first and the last sector bound it,
 * a discard of any size included.  While a reshape runs, a write behind the
 * frontier is done under the new map, and so is one inside it (it waits for
 * the reshape to pass); only one ahead of it may still be done under the old
 * map, or under the new one if the frontier passes it first, so both bound
 * it and the range is their hull, as raid5_bitmap_sector's (which looks at
 * the start alone; a range across the frontier is ahead at its other end).
 * Where a grow or a g-changing reshape puts a chunk on rows far apart in the
 * two maps, the rows in between are dirtied too.
 */
static void raidkm_bitmap_sector(struct mddev *mddev, sector_t *offset,
				 unsigned long *sectors)
{
	struct r5conf *conf = mddev->private;
	sector_t start = *offset, last = *offset + *sectors - 1;
	sector_t lo, hi;

	if (!*sectors)
		return;
	lo = raidkm_bitmap_row(conf, start, 0);
	hi = raidkm_bitmap_row(conf, last, 0) + conf->chunk_sectors;
	if (unlikely(conf->reshape_progress != MaxSector) &&
	    (get_reshape_loc(mddev, conf, start) == LOC_AHEAD_OF_RESHAPE ||
	     get_reshape_loc(mddev, conf, last) == LOC_AHEAD_OF_RESHAPE)) {
		lo = min(lo, raidkm_bitmap_row(conf, start, 1));
		hi = max(hi, raidkm_bitmap_row(conf, last, 1) +
			     conf->prev_chunk_sectors);
	}
	*offset = lo;
	*sectors = hi - lo;
}
#endif /* RAIDKM_MD_COUNTS_BITMAP */

static bool raid5_make_request(struct mddev *mddev, struct bio * bi)
{
	DEFINE_WAIT_FUNC(wait, woken_wake_function);
	bool on_wq;
	struct r5conf *conf = mddev->private;
	sector_t logical_sector;
	struct stripe_request_ctx *ctx;
	const int rw = bio_data_dir(bi);
	enum stripe_result res = STRIPE_SUCCESS;
	int s, stripe_cnt;

	if (unlikely(bi->bi_opf & REQ_PREFLUSH)) {
		int ret = log_handle_flush_request(conf, bi);

		if (ret == 0)
			return true;
		if (ret == -ENODEV) {
			if (md_flush_request(mddev, bi))
				return true;
		}
		/* ret == -EAGAIN, fallback */
	}

	/* native snapshots: origin rows -> physical rows, and the first write
	 * to a row a snapshot shares is redirected (raid_km-snap.c) */
	if (smp_load_acquire(&conf->snap) &&
	    raidkm_snap_map_bio(conf, &bi) == RK_SNAP_DONE)
		return true;

	md_write_start(mddev, bi);

	/* lost list: check the rows this touches if they need it, and fail a
	 * read of a block that cannot be rebuilt -- before any path below,
	 * the aligned bypass included */
	if (unlikely(conf->lost) && bio_sectors(bi)) {
		int lerr;

		/* a check is due: a worker does it and resubmits the bio */
		if (raidkm_lost_defer(conf, bi, rw)) {
			if (rw == WRITE)
				md_write_end(mddev);
			return true;
		}
		lerr = raidkm_lost_bio(conf, bi, rw);

		if (lerr) {
			if (lerr == -EAGAIN)
				bio_wouldblock_error(bi);
			else
				bio_io_error(bi);
			if (rw == WRITE)
				md_write_end(mddev);
			return true;
		}
	}

	/* stash-meta: a metadata write into a row the metadata-row map does
	 * not mark yet goes in only once its bit is on every member (a
	 * worker writes the map and resubmits it) */
	if (unlikely(conf->stash) && rw == WRITE) {
		int mret = raidkm_stash_map_defer(conf, bi);

		if (mret) {
			if (mret < 0)
				bio_wouldblock_error(bi);
			md_write_end(mddev);
			return true;
		}
	}

	/*
	 * If array is degraded, better not do chunk aligned read because
	 * later we might have to read it again in order to reconstruct
	 * data on failed drives.
	 */
	if (rw == READ && mddev->degraded == 0 &&
	    mddev->reshape_position == MaxSector &&
	    (!conf->csum || raidkm_csum_bio_verifiable(conf, bi))) {
		/*
		 * Native checksum no longer forfeits the bypass: a whole-4K
		 * aligned bypass read is verified at completion against the
		 * same per-block CRCs (raid5_align_endio -> verify_abio;
		 * inline on a resident tag, csum-workqueue otherwise), and a
		 * mismatch re-reads through the stripe cache, which rechecks
		 * and heals.  Only unaligned/partial-block reads -- which the
		 * per-4K CRCs cannot check -- still take the stripe path.
		 *
		 * Declustered arrays take the bypass too: the member is the
		 * dcl forward map + READ-side redirect for the slot
		 * (raidkm_dcl_read_pdisk), the returned sector is already the
		 * device sector, and the retry/recheck leg
		 * (retry_aligned_read) is (sector, group) stripe-identity
		 * aware.  The degraded==0 gate keeps the bypass off while a
		 * spare assignment is mid-flight (a live assignment implies a
		 * failed or still-recovering member).
		 */
		bi = chunk_aligned_read(mddev, bi);
		if (!bi)
			return true;
	}

	/* degraded: healthy-member chunks bypass, missing ones decode per row */
	if (rw == READ && mddev->degraded && READ_ONCE(conf->row_dread) &&
	    mddev->reshape_position == MaxSector) {
		bi = raidkm_row_read(mddev, bi);
		if (!bi)
			return true;
	}

	if (unlikely(bio_op(bi) == REQ_OP_DISCARD)) {
		make_discard_request(mddev, bi);
		md_write_end(mddev);
		return true;
	}

	logical_sector = bi->bi_iter.bi_sector & ~((sector_t)RAID5_STRIPE_SECTORS(conf)-1);
	bi->bi_next = NULL;

	/* Bail out if conflicts with reshape and REQ_NOWAIT is set */
	if ((bi->bi_opf & REQ_NOWAIT) &&
	    (conf->reshape_progress != MaxSector) &&
	    get_reshape_loc(mddev, conf, logical_sector) == LOC_INSIDE_RESHAPE) {
		bio_wouldblock_error(bi);
		if (rw == WRITE)
			md_write_end(mddev);
		return true;
	}
	md_account_bio(mddev, &bi);

	/* row map: a row this write is the first to touch since U changes
	 * state here, before any of its stripes or row writes can go out */
	if (rw == WRITE && conf->rowmap)
		raidkm_rowmap_note_write(conf, bi->bi_iter.bi_sector,
					 bio_sectors(bi));

	/* a bio of whole rows may go to the row layer, all of it -- before
	 * the stripe path's context is set up, which it does not need */
	if (rw == WRITE && raidkm_row_write_ok(mddev, conf, bi) &&
	    raidkm_row_write_bio(mddev, conf, bi)) {
		md_write_end(mddev);
		bio_endio(bi);
		return true;
	}

	/*
	 * From a pool, with a stripe bitmap as long as the array's largest bio
	 * (raid5_create_ctx_pool): an array whose row is over 1 MiB takes
	 * bios of a whole row (raid5_set_limits), more stripes than the fixed
	 * RAID5_MAX_REQ_STRIPES bitmap this used to be on the stack.
	 */
	ctx = mempool_alloc(conf->ctx_pool, GFP_NOIO);
	memset(ctx, 0, conf->ctx_size);
	ctx->first_sector = logical_sector;
	ctx->last_sector = bio_end_sector(bi);
	/*
	 * if r5l_handle_flush_request() didn't clear REQ_PREFLUSH,
	 * we need to flush journal device
	 */
	if (unlikely(bi->bi_opf & REQ_PREFLUSH))
		ctx->do_flush = true;

	stripe_cnt = DIV_ROUND_UP_SECTOR_T(ctx->last_sector - logical_sector,
					   RAID5_STRIPE_SECTORS(conf));
	bitmap_set(ctx->sectors_to_do, 0, stripe_cnt);

	pr_debug("raid456: %s, logical %llu to %llu\n", __func__,
		 bi->bi_iter.bi_sector, ctx->last_sector);

	if (likely(conf->reshape_progress == MaxSector)) {
		/*
		 * Lets start with the stripe with the lowest chunk offset in
		 * the first chunk. That has the best chances of creating IOs
		 * adjacent to previous IOs in case of sequential IO and thus
		 * creates the most sequential IO pattern. We don't bother with
		 * the optimization when reshaping as the performance benefit
		 * is not worth the complexity.
		 */
		logical_sector = raid5_bio_lowest_chunk_sector(conf, bi);
		on_wq = false;
	} else {
		add_wait_queue(&conf->wait_for_reshape, &wait);
		on_wq = true;
	}
	s = (logical_sector - ctx->first_sector) >> RAID5_STRIPE_SHIFT(conf);

	while (1) {
		res = make_stripe_request(mddev, conf, ctx, logical_sector,
					  bi);
		if (res == STRIPE_FAIL || res == STRIPE_WAIT_RESHAPE)
			break;

		if (res == STRIPE_RETRY)
			continue;

		if (res == STRIPE_SCHEDULE_AND_RETRY) {
			WARN_ON_ONCE(!on_wq);
			/*
			 * Must release the reference to batch_last before
			 * scheduling and waiting for work to be done,
			 * otherwise the batch_last stripe head could prevent
			 * raid5_activate_delayed() from making progress
			 * and thus deadlocking.
			 */
			if (ctx->batch_last) {
				raid5_release_stripe(ctx->batch_last);
				ctx->batch_last = NULL;
			}

			wait_woken(&wait, TASK_UNINTERRUPTIBLE,
				   MAX_SCHEDULE_TIMEOUT);
			continue;
		}

		s = find_next_bit_wrap(ctx->sectors_to_do, stripe_cnt, s);
		if (s == stripe_cnt)
			break;

		logical_sector = ctx->first_sector +
			(s << RAID5_STRIPE_SHIFT(conf));
	}
	if (unlikely(on_wq))
		remove_wait_queue(&conf->wait_for_reshape, &wait);

	if (ctx->batch_last)
		raid5_release_stripe(ctx->batch_last);

	if (rw == WRITE)
		md_write_end(mddev);

	mempool_free(ctx, conf->ctx_pool);
	if (res == STRIPE_WAIT_RESHAPE) {
#ifdef RAIDKM_MD_RESHAPE_COMPLETION
		/*
		 * md core without md_free_cloned_bio() (RHEL 10.3): ending
		 * the clone with a completion in bi_private ends its bitmap
		 * count and frees it, but leaves the original bio to md for
		 * the retry, as stock RHEL 10.3 raid5 does.
		 */
		DECLARE_COMPLETION_ONSTACK(done);

		WRITE_ONCE(bi->bi_private, &done);
		bio_endio(bi);
		wait_for_completion(&done);
#else
		md_free_cloned_bio(bi);
#endif
		return false;
	}

	bio_endio(bi);
	return true;
}

static sector_t raid5_size(struct mddev *mddev, sector_t sectors, int raid_disks);

/* ============================================================================
 * COW-staged online add-parity reshape (raidkm).  See
 * md-kmec/notes/reshape-cow-design.md.  Replaces the stripe-cache reshape body
 * for the m -> m+1 case (conf->prev_m < conf->m), which corrupts the rotating
 * layout via md's raid456-assuming frontier math.
 *
 * Per band (one stripe row; k data + parity, k FIXED): read the k data blocks
 * via the OLD layout, encode the NEW m parities, then STAGE the whole band into
 * a scratch region (new layout) and COMMIT it to the row's home, journaling
 * each phase so a crash is recoverable (redo-from-old / replay-from-scratch).
 * ==========================================================================*/
#ifdef RAIDKM_FAULT_INJECT
static enum raidkm_inject_action
raidkm_reshape_inject_decide(struct r5conf *conf, long band_idx, long last_band,
			     enum raidkm_reshape_phase phase);
#endif

static void raidkm_reshape_encode_page(int k, int m,
		unsigned char *g_gfni, unsigned char *g_base,
		unsigned char **src, unsigned char **dst)
{
	/* ec_encode_data_*_gfni self-wrap kernel_fpu; base is plain C. */
	if (isal_have_avx512_gfni())
		ec_encode_data_avx512_gfni(PAGE_SIZE, k, m, g_gfni, src, dst);
	else if (isal_have_gfni())
		ec_encode_data_avx2_gfni(PAGE_SIZE, k, m, g_gfni, src, dst);
	else
		ec_encode_data_base(PAGE_SIZE, k, m, g_base, src, dst);
}

/* Park the reshape thread (debug inject) until the reshape is interrupted.
 * Only used by the RAIDKM_FAULT_INJECT hooks, so __maybe_unused in production. */
static int __maybe_unused raidkm_reshape_park(struct mddev *mddev)
{
	while (!test_bit(MD_RECOVERY_INTR, &mddev->recovery) &&
	       !kthread_should_stop())
		msleep(100);
	return -EINTR;
}

/*
 * Write the staged band to per-disk @base (scratch or home): unit u = j*npages
 * + po writes page band[u] to disk j at sector base + po*PAGE_SECTORS.  @limit
 * caps the units written (a torn/partial write for fault injection).
 */
static int raidkm_reshape_write_units(struct r5conf *conf, struct page **band,
				      int Nnew, int npages, sector_t home_base,
				      bool to_scratch, int limit)
{
	int u, total = Nnew * npages, nfail = 0;

	for (u = 0; u < total && u < limit; u++) {
		int j = u / npages, po = u % npages;
		struct md_rdev *rdev = conf->disks[j].rdev;
		int ok;

		if (!rdev || test_bit(Faulty, &rdev->flags))
			continue;
		if (to_scratch)
			ok = raidkm_scratch_io(rdev,
				RAIDKM_RJ_SLOTS * RAIDKM_PAGE_SECTORS +
					(sector_t)po * RAIDKM_PAGE_SECTORS,
				band[u], REQ_OP_WRITE | REQ_FUA);
		else
			ok = sync_page_io(rdev,
				home_base + (sector_t)po * RAIDKM_PAGE_SECTORS,
				PAGE_SIZE, band[u], REQ_OP_WRITE | REQ_FUA, false);
		if (!ok) {
			/*
			 * A real write error mid-reshape (a healthy FUA write does
			 * not fail).  Fail the member so its now-stale slot is
			 * treated as MISSING — reads EC-reconstruct it from the
			 * survivors and recovery rebuilds it — instead of the band
			 * being journaled DONE with a silently-wrong home slot.
			 * md_error sets Faulty synchronously, so the remaining
			 * pages of this slot are skipped by the test above.
			 */
			md_error(conf->mddev, rdev);
			nfail++;
		}
	}
	return nfail ? -EIO : 0;
}

/*
 * A band that failed made no progress, and md asks for the same band again at
 * once.  The usual cause is a source block that fails its CRC check (or its
 * read): the band then fails every time until the block is healed, which a
 * read through the array of the not yet migrated region does from the old
 * geometry's parity, and the reshape resumes by itself.  Any other band error
 * (memory, a member write, the journal) is retried the same way.  Without a
 * pause each retry came within milliseconds: re-read, quiesce pulse, fail.
 * Wait before it, 10 ms doubling to 1 s; a band that migrates, or a new
 * reshape (raid5_start_reshape), resets it.  md ends the sync pass when a
 * band returns no progress and starts a new one from sector 0 at once, so
 * the back-off carries over passes.  There is no give-up: a block nothing
 * can heal costs one try a second until the array is stopped.  An
 * interrupted sync (stop, frozen, an inject park) does not wait and does not
 * double.  Called from the sync thread, the band unclaimed.
 */
#define RAIDKM_RESHAPE_RETRY_MIN_MS	10
#define RAIDKM_RESHAPE_RETRY_MAX_MS	1000

static bool raidkm_reshape_interrupted(struct mddev *mddev)
{
	return test_bit(MD_RECOVERY_INTR, &mddev->recovery) ||
	       kthread_should_stop() || signal_pending(current);
}

static void raidkm_reshape_band_backoff(struct r5conf *conf)
{
	struct mddev *mddev = conf->mddev;
	unsigned long end;
	unsigned int ms;

	if (raidkm_reshape_interrupted(mddev))
		return;
	ms = conf->reshape_retry_ms;
	ms = ms ? min(ms * 2, (unsigned int)RAIDKM_RESHAPE_RETRY_MAX_MS) :
		  RAIDKM_RESHAPE_RETRY_MIN_MS;
	conf->reshape_retry_ms = ms;
	/* in 10 ms slices: not every path that interrupts a sync wakes this
	 * thread (raid5_error sets MD_RECOVERY_INTR only), and interruptible,
	 * so a reshape waiting on an unhealable block is not a D-state task */
	end = jiffies + msecs_to_jiffies(ms);
	while (time_before(jiffies, end) && !raidkm_reshape_interrupted(mddev))
		schedule_timeout_interruptible(msecs_to_jiffies(10));
}

/* csum × reshape helpers (defined with the dcl band code below; both are
 * layout-agnostic — CRCs are keyed by PHYSICAL (disk, block), which is the
 * same key space for classic and declustered bands). */
static int raidkm_reshape_verify_src(struct r5conf *conf, int disk,
				     sector_t dev_sector, struct page *pg);
static void raidkm_reshape_csum_rekey(struct r5conf *conf, sector_t row,
				      struct page **band, int Nnew,
				      int npages);

static int raidkm_reshape_migrate_band(struct r5conf *conf,
		struct raidkm_reshape_ctx *ctx, sector_t row, sector_t last_band)
{
	struct mddev *mddev = conf->mddev;
	int Nold = conf->previous_raid_disks, mold = conf->prev_m;
	int Nnew = conf->raid_disks, mnew = conf->m;
	int k = Nnew - mnew;
	bool rot = conf->rotating;
	int chunk = conf->chunk_sectors;
	int npages = chunk / RAIDKM_PAGE_SECTORS;
	int total = Nnew * npages;
	int *new_ds, *new_ps, *old_ds, *old_ps;
	unsigned char **src, **dst;
	void *aux = NULL;
	int kold = Nold - mold;		/* old data-disk count (kold == k for
					 * add-parity; kold < k for add-data;
					 * kold > k for shrink-data) */
	struct page **band;
	sector_t home = row * chunk, old_rows;
	u64 old_data_chunks;
	u32 dcsum;
	int d, p, po, j, err = 0, lim;
#ifdef RAIDKM_FAULT_INJECT
	enum raidkm_inject_action act;
#endif

	if (Nnew > RAIDKM_MAX_STRIPE_DISKS)
		return -EINVAL;

	/*
	 * Off-stack the per-slot scratch: at the 255-disk field limit these six
	 * arrays would be an ~8 KiB stack frame.  One block, pointers first for
	 * alignment, then the ints.
	 */
	aux = kmalloc_array(Nnew, 2 * sizeof(*src) + 4 * sizeof(int), GFP_KERNEL);
	if (!aux)
		return -ENOMEM;
	src = aux;
	dst = src + Nnew;
	new_ds = (int *)(dst + Nnew);
	new_ps = new_ds + Nnew;
	old_ds = new_ps + Nnew;
	old_ps = old_ds + Nnew;

	raidkm_reshape_row_layout(Nnew, mnew, rot, row, new_ds, new_ps);

	band = kcalloc(total, sizeof(*band), GFP_KERNEL);
	if (!band) {
		err = -ENOMEM;
		goto out;
	}
	for (j = 0; j < total; j++) {
		band[j] = alloc_page(GFP_KERNEL);
		if (!band[j]) { err = -ENOMEM; goto out; }
	}

	/*
	 * Read the new row's k data chunks, each from the location it occupied
	 * under the OLD geometry, into its new data slot.  Logical chunk
	 * C = row*k + d lived at old row C/kold, data index C%kold — for
	 * add-parity kold == k so every chunk is old row `row`; for add-data
	 * kold < k so the data renumbers across (possibly several) old rows.
	 * Chunks at or beyond the old array's data (add-data only) are the grown
	 * capacity: zero them, so the new parity is the parity of zeros.
	 */
	old_rows = mddev->dev_sectors;
	sector_div(old_rows, chunk);
	old_data_chunks = old_rows * (u64)kold;
	for (d = 0; d < k; d++) {
		u64 chunk_no = (u64)row * k + d;
		sector_t old_row;
		int old_didx;
		struct md_rdev *rdev;
		sector_t src_sector;

		if (chunk_no >= old_data_chunks) {	/* grown capacity: zero data */
			for (po = 0; po < npages; po++)
				memset(page_address(band[new_ds[d] * npages + po]),
				       0, PAGE_SIZE);
			continue;
		}
		old_row = chunk_no;
		old_didx = sector_div(old_row, kold);
		src_sector = old_row * chunk;
		raidkm_reshape_row_layout(Nold, mold, rot, old_row, old_ds, old_ps);
		rdev = conf->disks[old_ds[old_didx]].rdev;
		if (!rdev || test_bit(Faulty, &rdev->flags)) {
			err = -EIO; goto out;		/* v1: non-degraded only */
		}
		for (po = 0; po < npages; po++) {
			if (!sync_page_io(rdev,
					  src_sector + (sector_t)po * RAIDKM_PAGE_SECTORS,
					  PAGE_SIZE, band[new_ds[d] * npages + po],
					  REQ_OP_READ, false)) {
				err = -EIO; goto out;
			}
			/* csum: fail the band closed on a rotted source — the
			 * NEW parity is computed FROM these bytes (heal via
			 * the old geometry, then resume; see verify_src). */
			if (conf->csum) {
				err = raidkm_reshape_verify_src(conf,
					old_ds[old_didx],
					src_sector +
					(sector_t)po * RAIDKM_PAGE_SECTORS,
					band[new_ds[d] * npages + po]);
				if (err)
					goto out;
			}
		}
	}

	/* encode the new m parities over the new row's k data blocks */
	for (po = 0; po < npages; po++) {
		for (d = 0; d < k; d++)
			src[d] = page_address(band[new_ds[d] * npages + po]);
		for (p = 0; p < mnew; p++)
			dst[p] = page_address(band[new_ps[p] * npages + po]);
		raidkm_reshape_encode_page(k, mnew, conf->ec_g_tbls_gfni,
					   conf->ec_g_tbls_base, src, dst);
	}

	dcsum = raidkm_reshape_band_csum(band, npages, new_ds, k);

	/* ---- STAGE: journal, then write the band to scratch ---- */
	err = raidkm_reshape_jwrite(conf, ctx, RAIDKM_PH_STAGE,
				    (u64)row * k, k, dcsum, conf->reshape_progress);
	if (err) goto out;
	lim = total;
#ifdef RAIDKM_FAULT_INJECT
	act = raidkm_reshape_inject_decide(conf, row, last_band, RAIDKM_PH_STAGE);
	if (act == RAIDKM_INJ_HANG) { err = raidkm_reshape_park(mddev); goto out; }
	if (act == RAIDKM_INJ_TORN) lim = total / 2;
#endif
	raidkm_reshape_write_units(conf, band, Nnew, npages, 0, true, lim);
#ifdef RAIDKM_FAULT_INJECT
	if (act == RAIDKM_INJ_TORN) { err = raidkm_reshape_park(mddev); goto out; }
#endif

	/* ---- COMMIT: journal (scratch durable), then write the band home ---- */
	err = raidkm_reshape_jwrite(conf, ctx, RAIDKM_PH_COMMIT,
				    (u64)row * k, k, dcsum, conf->reshape_progress);
	if (err) goto out;
	lim = total;
#ifdef RAIDKM_FAULT_INJECT
	act = raidkm_reshape_inject_decide(conf, row, last_band, RAIDKM_PH_COMMIT);
	if (act == RAIDKM_INJ_HANG) { err = raidkm_reshape_park(mddev); goto out; }
	if (act == RAIDKM_INJ_TORN) lim = total / 2;
#endif
	raidkm_reshape_write_units(conf, band, Nnew, npages, home, false, lim);
#ifdef RAIDKM_FAULT_INJECT
	if (act == RAIDKM_INJ_TORN) { err = raidkm_reshape_park(mddev); goto out; }
#endif
	/* csum: the home write moved every block to a new (disk, block) key
	 * (add-parity rotates slots between disks at the same sector;
	 * add-data moves rows too) — store the CRCs of what was written,
	 * inside the band's claim, before DONE unstalls readers. */
	if (conf->csum)
		raidkm_reshape_csum_rekey(conf, row, band, Nnew, npages);

	/* ---- DONE ---- */
	err = raidkm_reshape_jwrite(conf, ctx, RAIDKM_PH_DONE,
				    (u64)row * k, k, dcsum, conf->reshape_progress);
out:
	if (band) {
		for (j = 0; j < total; j++)
			if (band[j])
				__free_page(band[j]);
		kfree(band);
	}
	kfree(aux);
	return err;
}

/*
 * Reconstruct the missing chunks of a complete CURRENT-geometry band held in
 * @band (pages laid out as slot*npages + po).  @miss[0..nmiss) are the physical
 * slots whose on-disk copy was unreadable (a failed member).  Missing DATA
 * chunks are decoded from k survivors via gf_invert_matrix (the raw-page twin
 * of ops_run_compute_km); then ALL m parities are re-encoded from the
 * now-complete data, which also fills any missing PARITY slot.  Requires
 * nmiss <= m so that at least k survivors remain.  conf->ec_a_matrix is the
 * (k + m) x k generator for the current geometry.
 */
static int raidkm_reshape_reconstruct_band(struct r5conf *conf,
		struct page **band, int npages,
		const int *ds, const int *ps,
		const int *miss, int nmiss)
{
	int Nnew = conf->raid_disks, m = conf->m, k = Nnew - m;
	unsigned char *amat = conf->ec_a_matrix;
	unsigned char *B = NULL, *inv = NULL, *row1 = NULL, *dt = NULL;
	int *logrow, *datidx, *srcsl, nsrc = 0;	/* logical row / data index / survivors */
	bool *ismiss;
	unsigned char **src, **din;
	void *aux = NULL;
	int i, j, d, p, po, s, err = 0;

	if (!amat || k <= 0 || Nnew > RAIDKM_MAX_STRIPE_DISKS)
		return -EIO;

	/* Off-stack the per-slot scratch (~7 KiB frame at the 255-disk limit):
	 * one block, the two pointer arrays first, then the ints, then the bool. */
	aux = kmalloc_array(Nnew, 2 * sizeof(*src) + 3 * sizeof(int) + sizeof(bool),
			    GFP_KERNEL);
	if (!aux)
		return -ENOMEM;
	src    = aux;
	din    = src + Nnew;
	logrow = (int *)(din + Nnew);
	datidx = logrow + Nnew;
	srcsl  = datidx + Nnew;
	ismiss = (bool *)(srcsl + Nnew);

	for (i = 0; i < Nnew; i++) { logrow[i] = -1; datidx[i] = -1; ismiss[i] = false; }
	for (d = 0; d < k; d++) { logrow[ds[d]] = d; datidx[ds[d]] = d; }
	for (p = 0; p < m; p++)   logrow[ps[p]] = k + p;
	for (i = 0; i < nmiss; i++) ismiss[miss[i]] = true;

	/* k surviving slots (data or parity) to decode from */
	for (i = 0; i < Nnew && nsrc < k; i++)
		if (!ismiss[i])
			srcsl[nsrc++] = i;
	if (nsrc < k) {
		err = -EIO;			/* more than m members lost */
		goto out;
	}

	B   = kmalloc_array(k * k, 1, GFP_KERNEL);
	inv = kmalloc_array(k * k, 1, GFP_KERNEL);
	row1 = kmalloc_array(k, 1, GFP_KERNEL);
	dt  = kmalloc_array(k * 32, 1, GFP_KERNEL);
	if (!B || !inv || !row1 || !dt) { err = -ENOMEM; goto out; }

	/* decode matrix = generator rows of the k survivors, then invert */
	for (i = 0; i < k; i++)
		for (j = 0; j < k; j++)
			B[i * k + j] = amat[logrow[srcsl[i]] * k + j];
	if (gf_invert_matrix(B, inv, k) < 0) { err = -EIO; goto out; }	/* singular */

	/* reconstruct each missing DATA chunk: coeffs for data index d are inv[d] */
	for (i = 0; i < nmiss; i++) {
		s = miss[i];
		d = datidx[s];
		if (d < 0)
			continue;		/* parity slot: re-encoded below */
		for (j = 0; j < k; j++)
			row1[j] = inv[d * k + j];
		for (po = 0; po < npages; po++) {
			for (j = 0; j < k; j++)
				src[j] = page_address(band[srcsl[j] * npages + po]);
			raidkm_ec_row(row1, k, src,
				      page_address(band[s * npages + po]),
				      PAGE_SIZE, NULL, NULL, dt, false, NULL, 0,
				      NULL);
		}
	}

	/* re-encode all m parities from the now-complete data (fills missing
	 * parity slots; rewrites present ones with identical values) */
	for (po = 0; po < npages; po++) {
		unsigned char *pout[RAIDKM_MAX_M];

		for (d = 0; d < k; d++)
			din[d] = page_address(band[ds[d] * npages + po]);
		for (p = 0; p < m; p++)
			pout[p] = page_address(band[ps[p] * npages + po]);
		raidkm_reshape_encode_page(k, m, conf->ec_g_tbls_gfni,
					   conf->ec_g_tbls_base, din, pout);
	}
out:
	kfree(B); kfree(inv); kfree(row1); kfree(dt);
	kfree(aux);
	return err;
}

/*
 * Replay a COMMIT on assembly: the staged band in scratch (new geometry) is
 * complete and checksum-valid, but its copy to the row's home may have been
 * torn by a crash.  Re-read the band from scratch, verify @want_csum, and
 * (re)write it to home.  -EIO if the scratch band is corrupt (unreplayable).
 *
 * Degraded-tolerant: up to m members may be Faulty/unreadable (a disk lost
 * concurrently with the crash).  Their scratch chunks are EC-reconstructed
 * from the survivors; the home (re)write skips them — the normal recovery
 * rebuild restores those members afterwards.
 */
static int raidkm_reshape_replay_commit(struct r5conf *conf, sector_t row,
					u32 want_csum)
{
	int Nnew = conf->raid_disks, mnew = conf->m, k = Nnew - mnew;
	bool rot = conf->rotating;
	int chunk = conf->chunk_sectors, npages = chunk / RAIDKM_PAGE_SECTORS;
	int total = Nnew * npages;
	int *new_ds, *new_ps;
	int miss[RAIDKM_MAX_M], nmiss = 0;
	void *aux = NULL;
	struct page **band;
	sector_t home = row * chunk;
	u32 csum;
	int j, po, err = 0;

	if (Nnew > RAIDKM_MAX_STRIPE_DISKS)
		return -EINVAL;
	aux = kmalloc_array(Nnew, 2 * sizeof(int), GFP_KERNEL);
	if (!aux)
		return -ENOMEM;
	new_ds = aux;
	new_ps = new_ds + Nnew;
	raidkm_reshape_row_layout(Nnew, mnew, rot, row, new_ds, new_ps);
	band = kcalloc(total, sizeof(*band), GFP_KERNEL);
	if (!band) {
		err = -ENOMEM;
		goto out;
	}
	for (j = 0; j < total; j++) {
		band[j] = alloc_page(GFP_KERNEL);
		if (!band[j]) { err = -ENOMEM; goto out; }
	}
	/* Read each slot's scratch chunk.  A Faulty/unreadable member is not
	 * fatal: record it (up to m) and EC-reconstruct below from survivors. */
	for (j = 0; j < Nnew; j++) {
		struct md_rdev *rdev = conf->disks[j].rdev;
		bool ok = rdev && !test_bit(Faulty, &rdev->flags);

		for (po = 0; ok && po < npages; po++)
			if (!raidkm_scratch_io(rdev,
				RAIDKM_RJ_SLOTS * RAIDKM_PAGE_SECTORS +
					(sector_t)po * RAIDKM_PAGE_SECTORS,
				band[j * npages + po], REQ_OP_READ))
				ok = false;
		if (!ok) {
			if (nmiss < mnew)
				miss[nmiss] = j;
			nmiss++;
		}
	}
	if (nmiss > mnew) { err = -EIO; goto out; }	/* > m members lost */
	if (nmiss) {
		err = raidkm_reshape_reconstruct_band(conf, band, npages,
						      new_ds, new_ps, miss, nmiss);
		if (err) goto out;
	}
	csum = raidkm_reshape_band_csum(band, npages, new_ds, k);
	if (csum != want_csum) { err = -EIO; goto out; }	/* scratch corrupt */
	for (j = 0; j < Nnew; j++) {
		struct md_rdev *rdev = conf->disks[j].rdev;

		if (!rdev || test_bit(Faulty, &rdev->flags))
			continue;		/* failed member: rebuild restores it */
		for (po = 0; po < npages; po++)
			if (!sync_page_io(rdev,
					  home + (sector_t)po * RAIDKM_PAGE_SECTORS,
					  PAGE_SIZE, band[j * npages + po],
					  REQ_OP_WRITE | REQ_FUA, false)) {
				/*
				 * A committed home slot failed to (re)write:
				 * fault the member so it gets rebuilt and abort
				 * recovery (raidkm_reshape_recover aborts on
				 * err != 0) so the frontier never advances over
				 * a stale slot.
				 */
				md_error(conf->mddev, rdev);
				err = -EIO;
				goto out;
			}
	}
	/* a COMMIT-phase crash may have lost the band's CRC re-key stores;
	 * re-run it from the replayed (scratch) bytes — same content, same
	 * CRCs, closes the stale-key window for the torn band. */
	if (!err && conf->csum)
		raidkm_reshape_csum_rekey(conf, row, band, Nnew, npages);
out:
	if (band) {
		for (j = 0; j < total; j++)
			if (band[j])
				__free_page(band[j]);
		kfree(band);
	}
	kfree(aux);
	return err;
}

/*
 * Recover the in-flight band when assembling an interrupted add-parity reshape.
 * Read the journal (highest valid seq) and reconcile conf->reshape_progress with
 * it (the on-disk reshape_position may lag the journal):
 *   DONE   -> band committed; resume after it
 *   COMMIT -> replay scratch->home (idempotent), then resume after it
 *   STAGE  -> home untouched; redo the band from old data on resume
 * Runs in raid5_run, before the reshape thread resumes.
 */
/*
 * Crash-recovery replay for a declustered band whose COMMIT was interrupted:
 * the staged NEW-geometry row is complete in every member's scratch (STAGE
 * finished before the COMMIT journal record was written), so copy scratch ->
 * home for this device row.  No decode — the staged row already carries its
 * own per-group parity.  conf->dcl must already be the NEW map.
 */
static int raidkm_dcl_replay_commit(struct r5conf *conf, sector_t row)
{
	struct dcl_geom *nge = conf->dcl;
	int Nnew = nge->N, chunk = conf->chunk_sectors;
	int npages = chunk / RAIDKM_PAGE_SECTORS;
	int total = Nnew * npages;
	sector_t home = row * chunk;
	struct page **band;
	int j, po, err = 0;

	if (Nnew > RAIDKM_MAX_STRIPE_DISKS)
		return -EINVAL;
	band = kcalloc(total, sizeof(*band), GFP_KERNEL);
	if (!band)
		return -ENOMEM;
	for (j = 0; j < total; j++) {
		band[j] = alloc_page(GFP_KERNEL);
		if (!band[j]) { err = -ENOMEM; goto out; }
	}
	for (j = 0; j < Nnew; j++) {
		struct md_rdev *rdev = conf->disks[j].rdev;

		if (!rdev || test_bit(Faulty, &rdev->flags))
			continue;	/* absent member: rebuilt later, not here */
		for (po = 0; po < npages; po++)
			if (!raidkm_scratch_io(rdev,
					RAIDKM_RJ_SLOTS * RAIDKM_PAGE_SECTORS +
						(sector_t)po * RAIDKM_PAGE_SECTORS,
					band[j * npages + po], REQ_OP_READ)) {
				err = -EIO; goto out;
			}
	}
	err = raidkm_reshape_write_units(conf, band, Nnew, npages, home,
					 false, total);
	/* a COMMIT-phase crash may have lost the band's CRC re-key stores;
	 * re-run it from the replayed (scratch) bytes — same content, same
	 * CRCs, closes the stale-key window for the torn band. */
	if (!err && conf->csum)
		raidkm_reshape_csum_rekey(conf, row, band, Nnew, npages);
out:
	for (j = 0; j < total; j++)
		if (band[j])
			__free_page(band[j]);
	kfree(band);
	return err;
}

/*
 * Assembly-time recovery of an interrupted declustered pool-expansion reshape.
 * raidkm_dcl_load has already rebuilt the OLD map from the (not-yet-finalized)
 * rkdcl block into conf->dcl; the journal carries the new seed + geometry.
 * Rebuild the NEW map, install the dual geometry (prev_dcl = OLD, dcl = NEW),
 * replay a torn COMMIT from scratch, and set the frontier so md_do_sync ->
 * raidkm_reshape_dcl_cow resumes from the right band.  On a bad/foreign journal
 * (mid-reshape but unusable) fail closed rather than run on a stale map.
 */
/* defined later; the dcl recover rebuilds the group EC tables on a g/m change */
static int raidkm_build_ec(int m, int k, gfp_t gfp, unsigned char **a_out,
			   unsigned char **gg_out, unsigned char **gb_out);

static int raidkm_dcl_reshape_recover(struct r5conf *conf,
				      struct raidkm_reshape_journal *rj)
{
	struct mddev *mddev = conf->mddev;
	int chunk = conf->chunk_sectors;
	struct dcl_geom *oge = conf->dcl, *nge;
	u32 oldN  = le32_to_cpu(rj->old_raid_disks);
	u32 newN  = le32_to_cpu(rj->new_raid_disks);
	u32 old_g = le32_to_cpu(rj->dcl_old_g), old_s = le32_to_cpu(rj->dcl_old_s);
	u32 new_g = le32_to_cpu(rj->dcl_g),     new_s = le32_to_cpu(rj->dcl_s);
	u32 old_m = le32_to_cpu(rj->old_m),     new_m = le32_to_cpu(rj->new_m);
	u32 nbase = le32_to_cpu(rj->dcl_nbase);
	u64 old_seed = le64_to_cpu(rj->dcl_old_seed);
	u64 new_seed = le64_to_cpu(rj->dcl_new_seed);
	u64 row = le64_to_cpu(rj->frontier_row);
	u32 phase = le32_to_cpu(rj->phase);
	u32 old_k = old_g - old_m, new_k = new_g - new_m;
	bool ec_change;
	sector_t resume_row;
	int err;

	/*
	 * The journal must describe THIS array: the OLD geom rebuilt from the
	 * (not-yet-finalized) rkdcl block has to match the journal's OLD side
	 * exactly, and conf must already carry the NEW parity count and pool
	 * size (both set from new_layout at assembly).  Handles every forward
	 * transition — pool expansion (g/m/s fixed), add-parity (m,g up),
	 * add-data (k,g up) and spare-count (s changes, newN == oldN) — and
	 * the BACKWARD capacity-shrinking ones (pool shrink newN < oldN,
	 * spare-count increase), whose resume math mirrors below.
	 */
	if (!oge || oge->N != oldN || oge->g != old_g || oge->s != old_s ||
	    oge->m != old_m || oge->nbase != nbase || oge->seed != old_seed ||
	    (u32)conf->m != new_m || (u32)conf->raid_disks != newN ||
	    new_g < new_m + 1 || new_s < 1 ||
	    (newN - new_s) % new_g) {
		pr_warn("md/raid:%s: dcl reshape recover: foreign/mismatched journal (N %u->%u g %u->%u m %u->%u s %u->%u) — refusing\n",
			mdname(mddev), oldN, newN, old_g, new_g, old_m, new_m,
			old_s, new_s);
		return -EINVAL;
	}
	ec_change = (new_m != old_m || new_k != old_k);

	nge = raidkm_dcl_geom_new(newN, new_g, new_m, new_s, nbase, new_seed);
	if (!nge)
		return -ENOMEM;

	/*
	 * A group-geometry change (add-parity / add-data) alters the per-group
	 * (k,m), so the assembly-time EC tables — sized from the OLD on-disk k —
	 * no longer match the NEW map the migration writes with.  Rebuild both
	 * sets exactly as raidkm_dcl_start_reshape does for the live reshape: the
	 * NEW set for nge (used by migrate_band_dcl's encode) and the OLD set for
	 * oge (the un-migrated region).  Done before touching conf so a failure
	 * leaves it recoverable.
	 */
	if (ec_change) {
		unsigned char *na, *ngg, *ngb, *pa, *pgg, *pgb;

		if (raidkm_build_ec(new_m, new_k, GFP_KERNEL, &na, &ngg, &ngb)) {
			raidkm_dcl_geom_destroy(nge);
			return -ENOMEM;
		}
		if (raidkm_build_ec(old_m, old_k, GFP_KERNEL, &pa, &pgg, &pgb)) {
			kfree(na);
			kfree(ngg);
			kfree(ngb);
			raidkm_dcl_geom_destroy(nge);
			return -ENOMEM;
		}
		kfree(conf->ec_a_matrix);
		kfree(conf->ec_g_tbls_gfni);
		kfree(conf->ec_g_tbls_base);
		conf->ec_a_matrix    = na;
		conf->ec_g_tbls_gfni = ngg;
		conf->ec_g_tbls_base = ngb;
		kfree(conf->prev_ec_a_matrix);
		kfree(conf->prev_ec_g_tbls_gfni);
		kfree(conf->prev_ec_g_tbls_base);
		conf->prev_ec_a_matrix    = pa;
		conf->prev_ec_g_tbls_gfni = pgg;
		conf->prev_ec_g_tbls_base = pgb;
		conf->prev_m = old_m;
		conf->max_degraded = max_t(int, new_m, old_m);
	}

	/* install the dual map; from here free_conf frees both on any abort.
	 * (Assembly context — the array is not live, so the backward
	 * frontier-before-prev publication ordering is not needed here.) */
	conf->prev_dcl = oge;
	conf->dcl = nge;
	conf->previous_raid_disks = oldN;

	switch (phase) {
	case RAIDKM_PH_COMMIT:
		err = raidkm_dcl_replay_commit(conf, row);
		if (err) {
			pr_warn("md/raid:%s: dcl reshape recover: band %llu COMMIT replay failed (%d)\n",
				mdname(mddev), (unsigned long long)row, err);
			return err;		/* free_conf cleans up prev_dcl+dcl */
		}
		resume_row = raidkm_dcl_backward(oge, nge) ? row : row + 1;
		break;
	case RAIDKM_PH_DONE:
		/* band committed; resume after it.  Forward "after" is the next
		 * row UP (frontier = migrated-below bound, row + 1); backward
		 * "after" is the next row DOWN (frontier = migrated-at/above
		 * bound, row). */
		resume_row = raidkm_dcl_backward(oge, nge) ? row : row + 1;
		break;
	case RAIDKM_PH_STAGE:
	case RAIDKM_PH_IDLE:
	default:
		/* home intact; redo this band from the old map */
		resume_row = raidkm_dcl_backward(oge, nge) ? row + 1 : row;
		break;
	}

	spin_lock_irq(&conf->device_lock);
	conf->reshape_frontier_row = resume_row;
	/* logical progress at a resting frontier is frontier * new-row span in
	 * BOTH directions: forward it is the migrated-prefix end, backward the
	 * un-migrated-prefix end (the descending claim's lower edge). */
	conf->reshape_progress = resume_row *
		(sector_t)nge->ngroups * nge->k * chunk;
	conf->reshape_safe = conf->reshape_progress;
	spin_unlock_irq(&conf->device_lock);
	mddev->reshape_position = conf->reshape_progress;
	pr_info("md/raid:%s: dcl reshape recover: N %u->%u, journal band %llu phase %u -> resume at row %llu\n",
		mdname(mddev), oldN, newN, (unsigned long long)row, phase,
		(unsigned long long)resume_row);
	return 0;
}

static int raidkm_reshape_recover(struct r5conf *conf)
{
	struct mddev *mddev = conf->mddev;
	struct raidkm_reshape_journal rj;
	int chunk = conf->chunk_sectors;
	int k = conf->raid_disks - conf->m;
	sector_t jrow, frontier;
	u32 phase;
	int err;

	err = raidkm_reshape_jread(conf, &rj);
	if (err == -ENOENT) {
		/* No journal.  We are only called with the superblock saying a
		 * reshape is in flight, and a declustered reshape writes its
		 * first journal record (in raidkm_dcl_start_reshape) BEFORE the
		 * superblock records the reshape — so a journal-less mid-reshape
		 * dcl array is a reshape interrupted with an unreadable journal.
		 * Fail closed rather than run on a stale map: resuming without
		 * the dual map would fall through to the stock reshape path.
		 * (Keying on pool size alone would miss a spare-count change,
		 * which keeps raid_disks == dcl->N.) */
		if (conf->dcl) {
			pr_warn("md/raid:%s: dcl reshape in progress (pool %d, geometry N=%u) but no readable reshape journal — refusing\n",
				mdname(mddev), conf->raid_disks, conf->dcl->N);
			return -EINVAL;
		}
		return 0;			/* no in-flight band recorded */
	}
	if (err)
		return err;

	/* Declustered reshape has its own recovery (the classic band math below
	 * assumes a single-stripe geometry).  A stale journal on a healthy,
	 * finalized array is ignored: at finalize the rkdcl block is rewritten to
	 * the NEW geometry, so if the loaded conf->dcl already matches the
	 * journal's NEW side there is nothing to resume.  (Keying only on N would
	 * miss a spare-count change, which keeps N and only moves g/s/seed.) */
	if (le32_to_cpu(rj.kind) == RAIDKM_RESHAPE_KIND_DCL_POOL) {
		if (conf->dcl &&
		    (u32)conf->dcl->N == le32_to_cpu(rj.new_raid_disks) &&
		    (u32)conf->dcl->g == le32_to_cpu(rj.dcl_g) &&
		    (u32)conf->dcl->s == le32_to_cpu(rj.dcl_s) &&
		    conf->dcl->seed == le64_to_cpu(rj.dcl_new_seed))
			return 0;
		return raidkm_dcl_reshape_recover(conf, &rj);
	}

	jrow = le64_to_cpu(rj.band_start_chunk);
	sector_div(jrow, k);			/* band_start_chunk == row * k */
	phase = le32_to_cpu(rj.phase);

	/*
	 * Trust the record only if it describes THIS reshape: geometry and
	 * band range must match.  A checksum-valid but foreign record (a
	 * stale journal from a previous array on the same devices) must not
	 * steer recovery — treat it like an absent journal and let the
	 * superblock reshape_position govern.
	 */
	if (le32_to_cpu(rj.old_m) != conf->prev_m ||
	    le32_to_cpu(rj.new_m) != conf->m ||
	    le32_to_cpu(rj.old_raid_disks) != conf->previous_raid_disks ||
	    le32_to_cpu(rj.new_raid_disks) != conf->raid_disks ||
	    le32_to_cpu(rj.chunk_sectors) != conf->chunk_sectors ||
	    jrow * (sector_t)chunk >= mddev->dev_sectors) {
		pr_warn("md/raidkm:%s: ignoring foreign reshape journal record (band %llu phase %u, geometry %u/%u->%u/%u chunk %u)\n",
			mdname(mddev), (unsigned long long)jrow, phase,
			le32_to_cpu(rj.old_raid_disks), le32_to_cpu(rj.old_m),
			le32_to_cpu(rj.new_raid_disks), le32_to_cpu(rj.new_m),
			le32_to_cpu(rj.chunk_sectors));
		return 0;
	}

	if (phase == RAIDKM_PH_IDLE)
		return 0;			/* freshly initialized journal */

	switch (phase) {
	case RAIDKM_PH_COMMIT:
		err = raidkm_reshape_replay_commit(conf, jrow,
						   le32_to_cpu(rj.data_csum));
		if (err) {
			pr_warn("md/raidkm:%s: reshape recover: band %llu COMMIT replay failed (%d)\n",
				mdname(mddev), (unsigned long long)jrow, err);
			return err;
		}
		fallthrough;
	case RAIDKM_PH_DONE:
		/* band committed: resume PAST it — after it going forward,
		 * below it on a (descending) shrink */
		frontier = conf->previous_raid_disks > conf->raid_disks ?
			jrow : jrow + 1;
		break;
	case RAIDKM_PH_STAGE:
	default:
		/* home intact: redo this band from old */
		frontier = conf->previous_raid_disks > conf->raid_disks ?
			jrow + 1 : jrow;
		break;
	}

	spin_lock_irq(&conf->device_lock);
	conf->reshape_progress = frontier * (sector_t)chunk * k;
	conf->reshape_safe = conf->reshape_progress;
	spin_unlock_irq(&conf->device_lock);
	mddev->reshape_position = conf->reshape_progress;
	pr_info("md/raidkm:%s: reshape recover: journal band %llu phase %u -> resume at band %llu\n",
		mdname(mddev), (unsigned long long)jrow, phase,
		(unsigned long long)frontier);
	return 0;
}

/*
 * COW reshape handler — replaces reshape_request's stripe-cache body for the
 * add-parity (prev_m < m) case.  Migrates the band at @sector_nr (a per-disk
 * position), advances the frontier, and returns the per-disk sectors processed
 * (one chunk).  md_do_sync drives the loop and calls end_reshape when sector_nr
 * reaches the per-disk reshape size.
 */
static sector_t raidkm_reshape_cow(struct mddev *mddev, sector_t sector_nr,
				   int *skipped)
{
	struct r5conf *conf = mddev->private;
	int chunk = conf->chunk_sectors;
	int k = conf->raid_disks - conf->m;
	sector_t per_disk = mddev->dev_sectors;
	sector_t row = sector_nr, last_band = per_disk;
	struct raidkm_reshape_ctx ctx;
	int err;
	unsigned int noio_flag;

	/*
	 * md_do_sync always (re)starts the reshape at sector_nr 0 and relies on
	 * the personality to skip the already-done region.  On a resume jump
	 * straight to the frontier (conf->reshape_progress, set from the journal
	 * by raidkm_reshape_recover) instead of re-migrating committed bands —
	 * which would read their new-layout data as if it were old.
	 */
	if (sector_nr == 0 && conf->reshape_progress > 0 &&
	    conf->reshape_progress != MaxSector) {
		sector_t resume = conf->reshape_progress;

		sector_div(resume, k);		/* array sectors -> per-disk */
		mddev->curr_resync_completed = resume;
		*skipped = 1;
		return resume;
	}

	sector_div(row, chunk);
	sector_div(last_band, chunk);
	if (last_band)
		last_band -= 1;

	if (row == 0 || row == last_band)
		pr_debug("md/raidkm:%s: cow band row=%llu sector_nr=%llu dev_sectors=%llu chunk=%d k=%d last_band=%llu\n",
			 mdname(mddev), (u64)row, (u64)sector_nr,
			 (u64)mddev->dev_sectors, chunk, k, (u64)last_band);

	memset(&ctx, 0, sizeof(ctx));
	/* + RJ_SLOTS so band records always outrank the start-of-reshape
	 * journal-init IDLE records (seq 0..RJ_SLOTS-1) */
	ctx.jseq		= (u64)row * 4 + RAIDKM_RJ_SLOTS;
	ctx.old_m		= conf->prev_m;
	ctx.new_m		= conf->m;
	ctx.old_raid_disks	= conf->previous_raid_disks;
	ctx.new_raid_disks	= conf->raid_disks;
	ctx.chunk_sectors	= chunk;
	ctx.scratch_rows	= chunk / RAIDKM_PAGE_SECTORS;

	/*
	 * CLAIM the band: advance reshape_progress to its end so make_request
	 * stalls any NEW I/O to [reshape_safe, reshape_progress) — that window
	 * is exactly this band — while everything below reshape_safe proceeds
	 * immediately in the new geometry and everything above proceeds in the
	 * old.  Then drain I/O that entered before the claim (same quiesce
	 * pulse raid5_start_reshape uses), so the old-home blocks we are about
	 * to read cannot be concurrently re-written: without the claim a write
	 * racing the band migration would be silently lost when the staged
	 * (pre-write) content is committed home.
	 */
	spin_lock_irq(&conf->device_lock);
	conf->reshape_progress = (sector_nr + chunk) * k;
	spin_unlock_irq(&conf->device_lock);
	raid5_quiesce(mddev, true);
	raid5_quiesce(mddev, false);

	/*
	 * This kthread issues writes to the array's own members; the band,
	 * page and journal allocations inside migrate_band must not let direct
	 * reclaim recurse into writeback of a filesystem stacked on the array
	 * (which would block on the reshape window this very thread must
	 * advance) -> scope them GFP_NOIO, as resize_stripes does.
	 */
	noio_flag = memalloc_noio_save();
	err = raidkm_reshape_migrate_band(conf, &ctx, row, last_band);
	memalloc_noio_restore(noio_flag);
	if (err) {
		/* interrupted (inject park + stop) or I/O error: no progress.
		 * Unclaim the band (safe == progress -> empty stall window). */
		spin_lock_irq(&conf->device_lock);
		conf->reshape_progress = (sector_t)sector_nr * k;
		spin_unlock_irq(&conf->device_lock);
		wake_up(&conf->wait_for_reshape);
		raidkm_reshape_band_backoff(conf);
		*skipped = 1;
		return 0;
	}
	conf->reshape_retry_ms = 0;

	/*
	 * RELEASE the band: its DONE record is journaled, so crash recovery
	 * resumes strictly after it (raidkm_reshape_recover trusts the journal
	 * over the possibly-lagging superblock reshape_position).  That makes
	 * it safe to serve the migrated region in the new geometry right away,
	 * unlike the stock engine whose reshape_safe must lag the superblock
	 * write — so I/O below the frontier never waits longer than one band.
	 */
	spin_lock_irq(&conf->device_lock);
	conf->reshape_safe = conf->reshape_progress;
	spin_unlock_irq(&conf->device_lock);
	wake_up(&conf->wait_for_reshape);
	mddev->curr_resync_completed = sector_nr + chunk;
	mddev->reshape_position = conf->reshape_progress;
	set_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags);

	/*
	 * The band's I/O is fully synchronous (done above).  Report it as REAL
	 * progress, not "skipped": md_do_sync only accounts io_sectors for
	 * non-skipped sectors, and that accounting is what drives the
	 * sync_speed_{min,max} throttle (dm/LVM sets it via max_recovery_rate;
	 * with *skipped the reshape always runs at full tilt).  md_do_sync adds
	 * @chunk to mddev->recovery_active after we return and nothing would
	 * decrement it (hanging the reshape thread at the next barrier), so
	 * release it here — the transient negative is benign: md_do_sync is
	 * our single caller and only inspects recovery_active after its add.
	 */
	raidkm_done_sync(mddev, chunk, 1);
	return chunk;
}

/*
 * COW shrink driver (k -> k-1, m fixed, delta_disks == -1): the BACKWARD twin
 * of raidkm_reshape_cow.  The narrower geometry packs data DEEPER per disk
 * (C/k_new >= C/k_old), so the migration walks rows from the END down:
 * writing new row R only overwrites old-row-R cells whose chunks are already
 * migrated (old_row == R implies new_row >= R, and rows > R are done) or are
 * this band's own (read before write).  Frontier semantics are the stock
 * backwards ones: reshape_progress DECREASES from raid5_size to 0; the
 * un-migrated (ahead) region is BELOW it and served previous=1 at the OLD
 * width, the migrated region above it in the new geometry; the claimed band
 * is [reshape_progress, reshape_safe).  md_do_sync's sector_nr still counts
 * COMPLETED work 0 -> dev_sectors; we map it to the descending row.
 * raidkm_reshape_migrate_band is reused verbatim (it reads each of the new
 * row's k chunks from wherever the OLD geometry put it — kold > k is just
 * another renumbering; no chunk is ever beyond the old data, so its zero-fill
 * branch never fires).  See notes shrink-data-design.md.
 */
static sector_t raidkm_reshape_cow_shrink(struct mddev *mddev,
					  sector_t sector_nr, int *skipped)
{
	struct r5conf *conf = mddev->private;
	int chunk = conf->chunk_sectors;
	int k = conf->raid_disks - conf->m;	/* NEW (smaller) k */
	sector_t per_disk = mddev->dev_sectors;
	sector_t row, last_band = per_disk;
	struct raidkm_reshape_ctx ctx;
	int err;
	unsigned int noio_flag;

	sector_div(last_band, chunk);
	if (last_band)
		last_band -= 1;

	/*
	 * Resume jump: md_do_sync restarts at 0; the journal recovery left the
	 * (descending) frontier in conf->reshape_progress.  Completed work in
	 * per-disk sectors = per_disk - progress/k.  A fresh start has
	 * progress == raid5_size (nothing migrated) and skips nothing.
	 */
	if (sector_nr == 0 &&
	    conf->reshape_progress < raid5_size(mddev, 0, 0)) {
		sector_t done = conf->reshape_progress;

		sector_div(done, k);			/* frontier row * chunk */
		done = per_disk - done;
		if (done) {
			mddev->curr_resync_completed = done;
			*skipped = 1;
			return done;
		}
	}

	row = sector_nr;
	sector_div(row, chunk);
	row = last_band - row;				/* descending */

	memset(&ctx, 0, sizeof(ctx));
	/* jread picks the HIGHEST valid seq, so seq must track migration
	 * ORDER, not the row number — on this descending walk that is the
	 * completed-band count (the forward drivers' row*4 is the same thing
	 * because their order IS the row).  The record's band_start_chunk
	 * still carries the actual row for recovery. */
	ctx.jseq		= (u64)(last_band - row) * 4 + RAIDKM_RJ_SLOTS;
	ctx.old_m		= conf->prev_m;
	ctx.new_m		= conf->m;
	ctx.old_raid_disks	= conf->previous_raid_disks;
	ctx.new_raid_disks	= conf->raid_disks;
	ctx.chunk_sectors	= chunk;
	ctx.scratch_rows	= chunk / RAIDKM_PAGE_SECTORS;

	/*
	 * CLAIM the band: LOWER reshape_progress to the band's logical start
	 * so make_request stalls I/O to [reshape_progress, reshape_safe) —
	 * exactly this band — while everything below proceeds in the OLD
	 * geometry (previous=1, ahead-of-a-backwards-reshape) and everything
	 * above in the new.  Then drain pre-claim I/O with a quiesce pulse
	 * before reading the old cells, exactly as the forward driver does.
	 */
	spin_lock_irq(&conf->device_lock);
	conf->reshape_progress = (sector_t)row * k * chunk;
	spin_unlock_irq(&conf->device_lock);
	raid5_quiesce(mddev, true);
	raid5_quiesce(mddev, false);

	noio_flag = memalloc_noio_save();
	err = raidkm_reshape_migrate_band(conf, &ctx, row, last_band);
	memalloc_noio_restore(noio_flag);
	if (err) {
		/* no progress: unclaim (progress back to the band end ->
		 * empty stall window, safe == progress) */
		spin_lock_irq(&conf->device_lock);
		conf->reshape_progress = (sector_t)(row + 1) * k * chunk;
		spin_unlock_irq(&conf->device_lock);
		wake_up(&conf->wait_for_reshape);
		raidkm_reshape_band_backoff(conf);
		*skipped = 1;
		return 0;
	}
	conf->reshape_retry_ms = 0;

	/* RELEASE: the DONE record is journaled; publish the descent */
	spin_lock_irq(&conf->device_lock);
	conf->reshape_safe = conf->reshape_progress;
	spin_unlock_irq(&conf->device_lock);
	wake_up(&conf->wait_for_reshape);
	mddev->curr_resync_completed = sector_nr + chunk;
	mddev->reshape_position = conf->reshape_progress;
	set_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags);

	/* synchronous band I/O: report real progress (throttle accounting),
	 * releasing the recovery_active md_do_sync adds after we return —
	 * same contract as the forward driver. */
	raidkm_done_sync(mddev, chunk, 1);
	return chunk;
}

/* ==========================================================================
 * Declustered online pool-expansion reshape (N -> N', g/m/s fixed).
 * See notes/declustered-reshape-design.md.
 *
 * The migration unit is one NEW-geometry device row (== one physical chunk on
 * every pool disk).  For that row we scatter-READ its ngroups'*k data chunks
 * from wherever they live under the OLD map (conf->prev_dcl), re-encode the m
 * parities of each of the ngroups' groups under the NEW map (conf->dcl), zero
 * the s spare columns, then STAGE the whole row to the per-disk scratch and
 * COMMIT it to its home sector — reusing the classic COW journal + scratch +
 * write_units primitives verbatim.  Forward, row-monotone; overlap-safe because
 * the row index is not permuted and the wider pool packs data denser into lower
 * rows (design §2.1).  v1: non-degraded read only (like the classic band).
 * ==========================================================================*/

/*
 * csum × reshape (classic AND declustered bands): verify a migrated source
 * block against its stored CRC
 * before it is re-encoded under the new geometry.  The band's raw reads bypass
 * the stripe verify path, and the NEW parity is computed FROM these bytes — a
 * silently-rotted source block would otherwise be blessed into the new
 * geometry (its migrated CRC would flag it later, but the heal would then
 * decode the same rotted bytes straight back out of the new parity).  Failing
 * the band instead leaves the row in the OLD geometry, where the steady-state
 * recheck-then-heal path can still repair the block from the OLD parity; the
 * reshape resumes/re-triggers after a scrub.  An absent slot verifies nothing,
 * matching steady state.  Sleepable (band worker), mirroring
 * raidkm_dcl_csum_migrate's shard-mutex use.
 */
static int raidkm_reshape_verify_src(struct r5conf *conf, int disk,
					 sector_t dev_sector, struct page *pg)
{
	unsigned long blk = raidkm_csum_blkidx(conf, dev_sector);
	struct raidkm_csum_shard *s = raidkm_csum_shard_for(conf->csum, blk);
	bool present;
	u32 want, got;

	mutex_lock(&s->lock);
	present = raidkm_csum_expected(s, disk, blk, &want);
	mutex_unlock(&s->lock);
	if (!present)
		return 0;
	got = raidkm_block_crc(conf, pg, 0);
	if (got != want) {
		/* the band is retried, up to once a second, until the block is
		 * healed (raidkm_reshape_band_backoff): the first failure of a
		 * run of retries always, then a few lines a minute */
		static DEFINE_RATELIMIT_STATE(rs, 60 * HZ, 3);

		if (!conf->reshape_retry_ms || __ratelimit(&rs))
			pr_err("md/raid:%s: reshape: CRC mismatch on migrate read (disk %d sector %llu, stored %08x got %08x) — failing the band, retried until the block reads back right; read that region through the array to heal it (check/repair cannot run while the reshape is pending)\n",
			       mdname(conf->mddev), disk,
			       (unsigned long long)dev_sector, want, got);
		return -EIO;
	}
	return 0;
}

/*
 * csum × reshape (classic AND declustered bands): re-key the row's CRCs after
 * the home write.  Every
 * physical location the band overwrote had an OLD-geometry CRC stored under
 * the same (disk, blk) key; left alone each becomes a false mismatch on first
 * read (the heal backstop self-corrects those, but a whole reshape's worth is
 * a storm).  Store the CRC of the bytes written for every cell, matching the
 * steady-state write path's store-what-you-wrote: for migrated data this
 * equals the ORIGINAL stored CRC by construction — the band verified every
 * source block against it (raidkm_reshape_verify_src, mismatch fails the
 * band), and the in-memory band page is what was written — so end-to-end
 * detection survives the move exactly as raidkm_dcl_csum_migrate's
 * migrate-never-recompute rule intends.  Best-effort: a failed store leaves a
 * stale slot to the recheck-then-heal backstop, and a crash between the home
 * write and this pass loses at most one band's stores the same way (the
 * recover path re-runs this after replaying a torn COMMIT).  Sleepable.
 */
static void raidkm_reshape_csum_rekey(struct r5conf *conf, sector_t row,
					  struct page **band, int Nnew,
					  int npages)
{
	sector_t home = row * conf->chunk_sectors;
	int d, po;

	for (d = 0; d < Nnew; d++) {
		struct md_rdev *rdev = conf->disks[d].rdev;

		if (!rdev || test_bit(Faulty, &rdev->flags))
			continue;
		for (po = 0; po < npages; po++) {
			sector_t sec = home +
				(sector_t)po * RAIDKM_PAGE_SECTORS;

			raidkm_csum_store(conf, d,
					  raidkm_csum_blkidx(conf, sec),
					  raidkm_block_crc(conf,
						band[d * npages + po], 0));
		}
	}
}

static int raidkm_reshape_migrate_band_dcl(struct r5conf *conf,
		struct raidkm_reshape_ctx *ctx, sector_t row, sector_t last_band)
{
	struct mddev *mddev = conf->mddev;
	struct dcl_geom *oge = conf->prev_dcl;		/* OLD map (read side) */
	struct dcl_geom *nge = conf->dcl;		/* NEW map (write side) */
	int Nnew = nge->N, g = nge->g, k = nge->k, m = nge->m, ng = nge->ngroups;
	int chunk = conf->chunk_sectors;
	int npages = chunk / RAIDKM_PAGE_SECTORS;
	int total = Nnew * npages;
	unsigned char **src, **dst;
	struct page **band = NULL;
	void *aux = NULL;
	sector_t home = row * chunk, old_rows;
	u64 old_data_chunks;
	u32 dcsum = 0;
	int grp, slot, p, po, j, err = 0, lim;
#ifdef RAIDKM_FAULT_INJECT
	enum raidkm_inject_action act;
#endif

	if (Nnew > RAIDKM_MAX_STRIPE_DISKS)
		return -EINVAL;

	/* k data pointers + m parity pointers per group encode (k + m == g) */
	aux = kmalloc_array(g, sizeof(*src), GFP_KERNEL);
	if (!aux)
		return -ENOMEM;
	src = aux;
	dst = src + k;

	band = kcalloc(total, sizeof(*band), GFP_KERNEL);
	if (!band) {
		err = -ENOMEM;
		goto out;
	}
	for (j = 0; j < total; j++) {
		band[j] = alloc_page(GFP_KERNEL);
		if (!band[j]) { err = -ENOMEM; goto out; }
	}

	/* logical data chunks that existed in the OLD geometry (below are real
	 * data to migrate; at/above are grown capacity -> zero-filled). */
	old_rows = mddev->dev_sectors;
	sector_div(old_rows, chunk);
	old_data_chunks = old_rows * (u64)oge->ngroups * oge->k;

	/* 1. READ this new row's ngroups'*k data chunks from their OLD cells,
	 *    placing each at the band slot of the pool disk it will live on
	 *    under the NEW map. */
	for (grp = 0; grp < ng; grp++) {
		for (slot = 0; slot < k; slot++) {
			u64 c = (u64)row * ng * k + (u64)grp * k + slot;
			int ndisk = dcl_disk(nge, row, grp * g + slot);
			struct dcl_addr ao;
			struct md_rdev *rdev;

			if (c >= old_data_chunks) {		/* grown capacity */
				for (po = 0; po < npages; po++)
					memset(page_address(band[ndisk * npages + po]),
					       0, PAGE_SIZE);
				continue;
			}
			dcl_forward(oge, c, &ao);		/* old row + old disk */
			rdev = conf->disks[ao.disk].rdev;
			if (!rdev || test_bit(Faulty, &rdev->flags)) {
				err = -EIO; goto out;		/* v1: non-degraded */
			}
			for (po = 0; po < npages; po++) {
				if (!sync_page_io(rdev,
						  ao.row * chunk +
						  (sector_t)po * RAIDKM_PAGE_SECTORS,
						  PAGE_SIZE,
						  band[ndisk * npages + po],
						  REQ_OP_READ, false)) {
					err = -EIO; goto out;
				}
				if (conf->csum) {
					err = raidkm_reshape_verify_src(
						conf, ao.disk,
						ao.row * chunk +
						(sector_t)po * RAIDKM_PAGE_SECTORS,
						band[ndisk * npages + po]);
					if (err)
						goto out;
				}
			}
		}
	}

	/* 2. encode the m parities of each of the ngroups' groups under the NEW
	 *    map (k and m are unchanged by pool expansion, so the create-time
	 *    group EC tables apply — no rebuild). */
	for (grp = 0; grp < ng; grp++) {
		for (po = 0; po < npages; po++) {
			for (slot = 0; slot < k; slot++)
				src[slot] = page_address(
					band[dcl_disk(nge, row, grp * g + slot) *
					     npages + po]);
			for (p = 0; p < m; p++)
				dst[p] = page_address(
					band[dcl_disk(nge, row, grp * g + k + p) *
					     npages + po]);
			raidkm_reshape_encode_page(k, m, conf->ec_g_tbls_gfni,
						   conf->ec_g_tbls_base, src, dst);
		}
	}

	/* 3. zero the s spare columns of the new row */
	for (j = 0; j < (int)nge->s; j++) {
		int sd = dcl_disk(nge, row, ng * g + j);

		for (po = 0; po < npages; po++)
			memset(page_address(band[sd * npages + po]), 0, PAGE_SIZE);
	}

	/* content checksum over the whole staged row (used by crash recovery,
	 * a later phase; harmless on the happy path) */
	for (j = 0; j < total; j++)
		dcsum = crc32c(dcsum, page_address(band[j]), PAGE_SIZE);

	/* ---- STAGE: journal, then write the row to the per-disk scratch ---- */
	err = raidkm_reshape_jwrite(conf, ctx, RAIDKM_PH_STAGE,
				    (u64)row * ng * k, ng * k, dcsum,
				    conf->reshape_progress);
	if (err) goto out;
	lim = total;
#ifdef RAIDKM_FAULT_INJECT
	act = raidkm_reshape_inject_decide(conf, row, last_band, RAIDKM_PH_STAGE);
	if (act == RAIDKM_INJ_HANG) { err = raidkm_reshape_park(mddev); goto out; }
	if (act == RAIDKM_INJ_TORN) lim = total / 2;
#endif
	raidkm_reshape_write_units(conf, band, Nnew, npages, 0, true, lim);
#ifdef RAIDKM_FAULT_INJECT
	if (act == RAIDKM_INJ_TORN) { err = raidkm_reshape_park(mddev); goto out; }
#endif

	/* ---- COMMIT: journal (scratch durable), then write the row home ---- */
	err = raidkm_reshape_jwrite(conf, ctx, RAIDKM_PH_COMMIT,
				    (u64)row * ng * k, ng * k, dcsum,
				    conf->reshape_progress);
	if (err) goto out;
	lim = total;
#ifdef RAIDKM_FAULT_INJECT
	act = raidkm_reshape_inject_decide(conf, row, last_band, RAIDKM_PH_COMMIT);
	if (act == RAIDKM_INJ_HANG) { err = raidkm_reshape_park(mddev); goto out; }
	if (act == RAIDKM_INJ_TORN) lim = total / 2;
#endif
	raidkm_reshape_write_units(conf, band, Nnew, npages, home, false, lim);
#ifdef RAIDKM_FAULT_INJECT
	if (act == RAIDKM_INJ_TORN) { err = raidkm_reshape_park(mddev); goto out; }
#endif
	if (conf->csum)
		raidkm_reshape_csum_rekey(conf, row, band, Nnew, npages);

	/* ---- DONE ---- */
	err = raidkm_reshape_jwrite(conf, ctx, RAIDKM_PH_DONE,
				    (u64)row * ng * k, ng * k, dcsum,
				    conf->reshape_progress);
out:
	if (band) {
		for (j = 0; j < total; j++)
			if (band[j])
				__free_page(band[j]);
		kfree(band);
	}
	kfree(aux);
	return err;
}

/*
 * COW driver for the declustered pool-expansion reshape — the dcl twin of
 * raidkm_reshape_cow.  md_do_sync drives @sector_nr over the per-disk device
 * size; row = sector_nr / chunk is the migration unit.  The frontier is kept in
 * BOTH forms: reshape_frontier_row (device row, read by the map selectors) and
 * reshape_progress/safe (logical array sectors, read by make_request's stall
 * gating), the two consistent via reshape_progress = frontier * ngroups'*k *
 * chunk (design §3.2).
 */
static sector_t raidkm_reshape_dcl_cow(struct mddev *mddev, sector_t sector_nr,
				       int *skipped)
{
	struct r5conf *conf = mddev->private;
	struct dcl_geom *nge = conf->dcl;
	int chunk = conf->chunk_sectors;
	u64 new_span = (u64)nge->ngroups * nge->k;	/* logical chunks / new row */
	sector_t per_disk = mddev->dev_sectors;
	sector_t row = sector_nr, last_band = per_disk;
	bool backward = raidkm_dcl_backward(conf->prev_dcl, nge);
	sector_t nrows;
	struct raidkm_reshape_ctx ctx;
	unsigned int noio_flag;
	int err;

	nrows = per_disk;
	sector_div(nrows, chunk);

	/* resume jump: on assembly md_do_sync restarts at 0; skip the already
	 * completed work (frontier restored from the journal by recovery).
	 * Forward migrates rows 0..F-1, so completed == F rows; backward
	 * (shrink) migrates rows nrows-1..F, so completed == nrows - F rows.
	 * A fresh reshape (forward F == 0, backward F == nrows) skips nothing. */
	if (sector_nr == 0) {
		sector_t done_rows = backward ?
			nrows - conf->reshape_frontier_row :
			conf->reshape_frontier_row;

		if (done_rows > 0) {
			sector_t resume = done_rows * (sector_t)chunk;

			mddev->curr_resync_completed = resume;
			*skipped = 1;
			return resume;
		}
	}

	sector_div(row, chunk);
	sector_div(last_band, chunk);
	if (last_band)
		last_band -= 1;
	if (backward)
		row = last_band - row;			/* descending walk */

	memset(&ctx, 0, sizeof(ctx));
	/* jread picks the HIGHEST valid seq, so seq must track migration
	 * ORDER, not the row number — on the descending walk that is the
	 * completed-band count (the forward walk's row IS its order). */
	ctx.jseq		= (backward ? (u64)(last_band - row)
					    : (u64)row) * 4 + RAIDKM_RJ_SLOTS;
	ctx.old_m		= conf->prev_m;	/* differs from new_m on add-parity */
	ctx.new_m		= conf->m;
	ctx.old_raid_disks	= conf->previous_raid_disks;
	ctx.new_raid_disks	= conf->raid_disks;
	ctx.chunk_sectors	= chunk;
	ctx.scratch_rows	= chunk / RAIDKM_PAGE_SECTORS;
	ctx.kind		= RAIDKM_RESHAPE_KIND_DCL_POOL;
	ctx.dcl_g		= nge->g;		/* NEW group geometry */
	ctx.dcl_s		= nge->s;
	ctx.dcl_nbase		= nge->nbase;
	ctx.dcl_old_g		= conf->prev_dcl->g;	/* OLD, for a g/m/s change */
	ctx.dcl_old_s		= conf->prev_dcl->s;
	ctx.dcl_old_seed	= conf->prev_dcl->seed;
	ctx.dcl_new_seed	= nge->seed;
	ctx.frontier_row	= row;		/* recovery resumes from here */

	/*
	 * CLAIM this new row's logical range so make_request stalls I/O to it
	 * while either side of the frontier proceeds in its own geometry.
	 * Forward: advance reshape_progress to the range's END — the stall
	 * window is [reshape_safe, reshape_progress).  Backward: LOWER
	 * reshape_progress to the range's START — the window is
	 * [reshape_progress, reshape_safe), matching the backwards
	 * ahead_of_reshape() rule (un-migrated == below progress).  The
	 * frontier row is NOT moved yet, so the map selectors still treat
	 * this row as old until DONE.  Then drain pre-claim I/O with a
	 * quiesce pulse before reading the old cells.
	 */
	spin_lock_irq(&conf->device_lock);
	if (backward)
		conf->reshape_progress = (sector_t)row * new_span * chunk;
	else
		conf->reshape_progress = (sector_t)(row + 1) * new_span * chunk;
	spin_unlock_irq(&conf->device_lock);
	raid5_quiesce(mddev, true);
	raid5_quiesce(mddev, false);

	noio_flag = memalloc_noio_save();
	err = raidkm_reshape_migrate_band_dcl(conf, &ctx, row, last_band);
	memalloc_noio_restore(noio_flag);
	if (err) {
		/* no progress: unclaim (progress back to the band's resting
		 * edge -> empty stall window, safe == progress) */
		spin_lock_irq(&conf->device_lock);
		if (backward)
			conf->reshape_progress =
				(sector_t)(row + 1) * new_span * chunk;
		else
			conf->reshape_progress =
				(sector_t)row * new_span * chunk;
		spin_unlock_irq(&conf->device_lock);
		wake_up(&conf->wait_for_reshape);
		raidkm_reshape_band_backoff(conf);
		*skipped = 1;
		return 0;
	}
	conf->reshape_retry_ms = 0;

	/*
	 * RELEASE: publish the frontier move to the map selectors FIRST
	 * (so a waking make_request that reclassifies this row as migrated maps
	 * it through the new geometry), then move reshape_safe to unstall it.
	 * Forward the frontier advances to row+1 (migrated == rows below it);
	 * backward it descends to row (migrated == rows at/above it).
	 */
	WRITE_ONCE(conf->reshape_frontier_row, backward ? row : row + 1);
	spin_lock_irq(&conf->device_lock);
	conf->reshape_safe = conf->reshape_progress;
	spin_unlock_irq(&conf->device_lock);
	wake_up(&conf->wait_for_reshape);
	mddev->curr_resync_completed = sector_nr + chunk;
	mddev->reshape_position = conf->reshape_progress;
	set_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags);

	raidkm_done_sync(mddev, chunk, 1);
	return chunk;
}

static sector_t reshape_request(struct mddev *mddev, sector_t sector_nr, int *skipped)
{
	/* reshaping is quite different to recovery/resync so it is
	 * handled quite separately ... here.
	 *
	 * On each call to sync_request, we gather one chunk worth of
	 * destination stripes and flag them as expanding.
	 * Then we find all the source stripes and request reads.
	 * As the reads complete, handle_stripe will copy the data
	 * into the destination stripe and release that stripe.
	 */
	struct r5conf *conf = mddev->private;
	struct stripe_head *sh;
	struct md_rdev *rdev;
	sector_t first_sector, last_sector;
	int raid_disks = conf->previous_raid_disks;
	/*
	 * The reshape maps logical sectors via the data-disk count of each
	 * geometry.  For add-parity the data count is UNCHANGED (k); only the
	 * parity count grows, so the previous geometry's data count must use
	 * prev_m (raid_disks - max_degraded would use the new m and give k-1,
	 * mis-mapping every source block).  For grow-data prev_m == m, so this
	 * is the prior behavior; new_data_disks always uses the current m.
	 */
	int data_disks = raid_disks - conf->prev_m;
	int new_data_disks = conf->raid_disks - conf->m;
	int i;
	int dd_idx;
	sector_t writepos, readpos, safepos;
	sector_t stripe_addr;
	int reshape_sectors;
	struct list_head stripes;
	sector_t retn;

	/* raidkm disk-adding reshapes (add-parity m->m+1, or add-data k->k+1) use
	 * the COW-staged migration instead of the stripe-cache reshape: it avoids
	 * the rotating-layout corruption AND the data_offset out-of-place shift, so
	 * the same path can later be driven under device-mapper. */
	/* declustered reshapes are detected by the dual map (prev_dcl set), which
	 * also covers a spare-count change where the pool size is unchanged
	 * (delta_disks == 0, previous_raid_disks == raid_disks). */
	if (is_raidkm(conf) && conf->dcl && conf->prev_dcl)
		return raidkm_reshape_dcl_cow(mddev, sector_nr, skipped);
	if (is_raidkm(conf) && conf->previous_raid_disks < conf->raid_disks)
		return raidkm_reshape_cow(mddev, sector_nr, skipped);
	if (is_raidkm(conf) && conf->previous_raid_disks > conf->raid_disks)
		return raidkm_reshape_cow_shrink(mddev, sector_nr, skipped);

	if (sector_nr == 0) {
		/* If restarting in the middle, skip the initial sectors */
		if (mddev->reshape_backwards &&
		    conf->reshape_progress < raid5_size(mddev, 0, 0)) {
			sector_nr = raid5_size(mddev, 0, 0)
				- conf->reshape_progress;
		} else if (mddev->reshape_backwards &&
			   conf->reshape_progress == MaxSector) {
			/* shouldn't happen, but just in case, finish up.*/
			sector_nr = MaxSector;
		} else if (!mddev->reshape_backwards &&
			   conf->reshape_progress > 0)
			sector_nr = conf->reshape_progress;
		sector_div(sector_nr, new_data_disks);
		if (sector_nr) {
			mddev->curr_resync_completed = sector_nr;
			sysfs_notify_dirent_safe(mddev->sysfs_completed);
			*skipped = 1;
			retn = sector_nr;
			goto finish;
		}
	}

	/* We need to process a full chunk at a time.
	 * If old and new chunk sizes differ, we need to process the
	 * largest of these
	 */

	reshape_sectors = max(conf->chunk_sectors, conf->prev_chunk_sectors);

	/* We update the metadata at least every 10 seconds, or when
	 * the data about to be copied would over-write the source of
	 * the data at the front of the range.  i.e. one new_stripe
	 * along from reshape_progress new_maps to after where
	 * reshape_safe old_maps to
	 */
	writepos = conf->reshape_progress;
	sector_div(writepos, new_data_disks);
	readpos = conf->reshape_progress;
	sector_div(readpos, data_disks);
	safepos = conf->reshape_safe;
	sector_div(safepos, data_disks);
	if (mddev->reshape_backwards) {
		if (WARN_ON(writepos < reshape_sectors))
			return MaxSector;

		writepos -= reshape_sectors;
		readpos += reshape_sectors;
		safepos += reshape_sectors;
	} else {
		writepos += reshape_sectors;
		/* readpos and safepos are worst-case calculations.
		 * A negative number is overly pessimistic, and causes
		 * obvious problems for unsigned storage.  So clip to 0.
		 */
		readpos -= min_t(sector_t, reshape_sectors, readpos);
		safepos -= min_t(sector_t, reshape_sectors, safepos);
	}

	/* Having calculated the 'writepos' possibly use it
	 * to set 'stripe_addr' which is where we will write to.
	 */
	if (mddev->reshape_backwards) {
		if (WARN_ON(conf->reshape_progress == 0))
			return MaxSector;

		stripe_addr = writepos;
		if (WARN_ON((mddev->dev_sectors &
		    ~((sector_t)reshape_sectors - 1)) -
		    reshape_sectors - stripe_addr != sector_nr))
			return MaxSector;
	} else {
		if (WARN_ON(writepos != sector_nr + reshape_sectors))
			return MaxSector;

		stripe_addr = sector_nr;
	}

	/* 'writepos' is the most advanced device address we might write.
	 * 'readpos' is the least advanced device address we might read.
	 * 'safepos' is the least address recorded in the metadata as having
	 *     been reshaped.
	 * If there is a min_offset_diff, these are adjusted either by
	 * increasing the safepos/readpos if diff is negative, or
	 * increasing writepos if diff is positive.
	 * If 'readpos' is then behind 'writepos', there is no way that we can
	 * ensure safety in the face of a crash - that must be done by userspace
	 * making a backup of the data.  So in that case there is no particular
	 * rush to update metadata.
	 * Otherwise if 'safepos' is behind 'writepos', then we really need to
	 * update the metadata to advance 'safepos' to match 'readpos' so that
	 * we can be safe in the event of a crash.
	 * So we insist on updating metadata if safepos is behind writepos and
	 * readpos is beyond writepos.
	 * In any case, update the metadata every 10 seconds.
	 * Maybe that number should be configurable, but I'm not sure it is
	 * worth it.... maybe it could be a multiple of safemode_delay???
	 */
	if (conf->min_offset_diff < 0) {
		safepos += -conf->min_offset_diff;
		readpos += -conf->min_offset_diff;
	} else
		writepos += conf->min_offset_diff;

	if ((mddev->reshape_backwards
	     ? (safepos > writepos && readpos < writepos)
	     : (safepos < writepos && readpos > writepos)) ||
	    time_after(jiffies, conf->reshape_checkpoint + 10*HZ)) {
		/* Cannot proceed until we've updated the superblock... */
		wait_event(conf->wait_for_reshape,
			   atomic_read(&conf->reshape_stripes)==0
			   || test_bit(MD_RECOVERY_INTR, &mddev->recovery));
		if (atomic_read(&conf->reshape_stripes) != 0)
			return 0;
		mddev->reshape_position = conf->reshape_progress;
		mddev->curr_resync_completed = sector_nr;
		if (!mddev->reshape_backwards)
			/* Can update recovery_offset */
			rdev_for_each(rdev, mddev)
				if (rdev->raid_disk >= 0 &&
				    !test_bit(Journal, &rdev->flags) &&
				    !test_bit(In_sync, &rdev->flags) &&
				    rdev->recovery_offset < sector_nr)
					rdev->recovery_offset = sector_nr;

		conf->reshape_checkpoint = jiffies;
		set_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags);
		md_wakeup_thread(mddev->thread);
		wait_event(mddev->sb_wait, mddev->sb_flags == 0 ||
			   test_bit(MD_RECOVERY_INTR, &mddev->recovery));
		if (test_bit(MD_RECOVERY_INTR, &mddev->recovery))
			return 0;
		spin_lock_irq(&conf->device_lock);
		conf->reshape_safe = mddev->reshape_position;
		spin_unlock_irq(&conf->device_lock);
		wake_up(&conf->wait_for_reshape);
		sysfs_notify_dirent_safe(mddev->sysfs_completed);
	}

	INIT_LIST_HEAD(&stripes);
	for (i = 0; i < reshape_sectors; i += RAID5_STRIPE_SECTORS(conf)) {
		int j;
		int skipped_disk = 0;
		sh = raid5_get_active_stripe(conf, NULL, stripe_addr+i, 0,
					     R5_GAS_NOQUIESCE);
		set_bit(STRIPE_EXPANDING, &sh->state);
		atomic_inc(&conf->reshape_stripes);
		/* If any of this stripe is beyond the end of the old
		 * array, then we need to zero those blocks
		 */
		for (j=sh->disks; j--;) {
			sector_t s;
			/* Skip every parity slot: P (raid5), P+Q (raid6), or all
			 * m parities incl. the intermediates (raidkm m>2).  Using
			 * is_parity_disk keeps this correct for arbitrary m and
			 * is identical to the old pd_idx/qd_idx test for raid4/5/6. */
			if (is_parity_disk(sh, j))
				continue;
			s = raid5_compute_blocknr(sh, j, 0);
			if (s < raid5_size(mddev, 0, 0)) {
				skipped_disk = 1;
				continue;
			}
			memset(page_address(sh->dev[j].page), 0, RAID5_STRIPE_SIZE(conf));
			set_bit(R5_Expanded, &sh->dev[j].flags);
			set_bit(R5_UPTODATE, &sh->dev[j].flags);
		}
		if (!skipped_disk) {
			set_bit(STRIPE_EXPAND_READY, &sh->state);
			set_bit(STRIPE_HANDLE, &sh->state);
		}
		list_add(&sh->lru, &stripes);
	}
	spin_lock_irq(&conf->device_lock);
	if (mddev->reshape_backwards)
		conf->reshape_progress -= reshape_sectors * new_data_disks;
	else
		conf->reshape_progress += reshape_sectors * new_data_disks;
	spin_unlock_irq(&conf->device_lock);
	/* Ok, those stripe are ready. We can start scheduling
	 * reads on the source stripes.
	 * The source stripes are determined by mapping the first and last
	 * block on the destination stripes.
	 */
	first_sector =
		raid5_compute_sector(conf, stripe_addr*(new_data_disks),
				     1, &dd_idx, NULL);
	last_sector =
		raid5_compute_sector(conf, ((stripe_addr+reshape_sectors)
					    * new_data_disks - 1),
				     1, &dd_idx, NULL);
	if (last_sector >= mddev->dev_sectors)
		last_sector = mddev->dev_sectors - 1;
	while (first_sector <= last_sector) {
		sh = raid5_get_active_stripe(conf, NULL, first_sector, 0,
				R5_GAS_PREVIOUS | R5_GAS_NOQUIESCE);
		set_bit(STRIPE_EXPAND_SOURCE, &sh->state);
		set_bit(STRIPE_HANDLE, &sh->state);
		raid5_release_stripe(sh);
		first_sector += RAID5_STRIPE_SECTORS(conf);
	}
	/* Now that the sources are clearly marked, we can release
	 * the destination stripes
	 */
	while (!list_empty(&stripes)) {
		sh = list_entry(stripes.next, struct stripe_head, lru);
		list_del_init(&sh->lru);
		raid5_release_stripe(sh);
	}
	/* If this takes us to the resync_max point where we have to pause,
	 * then we need to write out the superblock.
	 */
	sector_nr += reshape_sectors;
	retn = reshape_sectors;
finish:
	if (mddev->curr_resync_completed > mddev->resync_max ||
	    (sector_nr - mddev->curr_resync_completed) * 2
	    >= mddev->resync_max - mddev->curr_resync_completed) {
		/* Cannot proceed until we've updated the superblock... */
		wait_event(conf->wait_for_reshape,
			   atomic_read(&conf->reshape_stripes) == 0
			   || test_bit(MD_RECOVERY_INTR, &mddev->recovery));
		if (atomic_read(&conf->reshape_stripes) != 0)
			goto ret;
		mddev->reshape_position = conf->reshape_progress;
		mddev->curr_resync_completed = sector_nr;
		if (!mddev->reshape_backwards)
			/* Can update recovery_offset */
			rdev_for_each(rdev, mddev)
				if (rdev->raid_disk >= 0 &&
				    !test_bit(Journal, &rdev->flags) &&
				    !test_bit(In_sync, &rdev->flags) &&
				    rdev->recovery_offset < sector_nr)
					rdev->recovery_offset = sector_nr;
		conf->reshape_checkpoint = jiffies;
		set_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags);
		md_wakeup_thread(mddev->thread);
		wait_event(mddev->sb_wait,
			   !test_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags)
			   || test_bit(MD_RECOVERY_INTR, &mddev->recovery));
		if (test_bit(MD_RECOVERY_INTR, &mddev->recovery))
			goto ret;
		spin_lock_irq(&conf->device_lock);
		conf->reshape_safe = mddev->reshape_position;
		spin_unlock_irq(&conf->device_lock);
		wake_up(&conf->wait_for_reshape);
		sysfs_notify_dirent_safe(mddev->sysfs_completed);
	}
ret:
	return retn;
}

/* Checkpoint the population journal when the runtime mark has advanced far
 * enough past the last checkpoint.  Sync-thread context (blocking OK). */
#define RKDCL_REB_CHK_SECTORS	(16 * 1024 * 2)		/* 16 MiB of rows
	 * between checkpoints: 14 FUA'd 4K block writes each — noise next to
	 * the population I/O itself, and a tight resume bound after a crash */
static void raidkm_dcl_maybe_checkpoint(struct r5conf *conf)
{
	u64 mark = (u64)atomic64_read(&conf->reb_mark);

	if (mark - conf->reb_journal_mark >= RKDCL_REB_CHK_SECTORS)
		raidkm_dcl_journal_write(conf, false);
}

static inline bool raidkm_dcl_pop_room(struct r5conf *conf, u64 firstg,
				       u64 lastg)
{
	u64 base = (u64)atomic64_read(&conf->reb_mark) >>
		   RAID5_STRIPE_SHIFT(conf);

	/* Past the window is safe only when nothing before these addresses is
	 * still unfinished: pop_done() then takes them in order, each one AT
	 * the base, so none can overrun it.  That also keeps a row wider than
	 * the window admissible (a reshape can grow the chunk after load). */
	return lastg < base + conf->reb_win_size || firstg <= base;
}

/*
 * Population backpressure.
 *
 * raidkm_dcl_pop_done() records finished addresses in a window of
 * reb_win_size granules above the oldest unfinished one (reb_mark) and can
 * only drop anything past it — and a dropped address stops the mark for the
 * rest of the pass, so md re-scans, and on a large, fast array that repeats
 * forever.  The window was sized against md's sync flight window, but that
 * bounds how many stripes are in flight, not how far finished granules can
 * run ahead of the oldest one: that distance is sync speed times the delay
 * of the single slowest stripe, and at 600 MiB/s 64 MiB is a tenth of a
 * second.
 *
 * So bound the producer.  This thread issues or skips every population
 * address and reb_mark never moves backwards within a pass, so if it never
 * issues or skips one at or past reb_mark + window, no completion can land
 * outside the window.  When it would, it waits here instead.
 *
 * What it waits for is one slow stripe.  With rk_bio_sort that stripe's bios
 * may be parked in the ordered-submission queue, which drains at
 * PENDING_IO_MAX or when raid5d's loop exits, and with this thread paused
 * neither is guaranteed soon — so flush it and kick raid5d (delayed and
 * preread-held stripes too) on every lap.  Sleeping also flushes
 * md_do_sync's own plug.
 *
 * @first, @last: the address range the caller is about to issue or feed.
 * Returns false once the sync is interrupted (stop, freeze, error): the
 * caller returns 0, md_do_sync ends the pass, and population resumes from
 * the mark.
 */
static bool raidkm_dcl_pop_admit(struct r5conf *conf, sector_t first,
				 sector_t last)
{
	struct mddev *mddev = conf->mddev;
	u64 firstg = (u64)first >> RAID5_STRIPE_SHIFT(conf);
	u64 lastg = (u64)last >> RAID5_STRIPE_SHIFT(conf);
	unsigned long t0 = jiffies;
	bool warned = false, waited = false;

	while (!raidkm_dcl_pop_room(conf, firstg, lastg)) {
		if (!waited) {	/* rk_dcl_populate "backpressure waits" */
			atomic64_inc(&conf->reb_win_waits);
			waited = true;
		}
		if (test_bit(MD_RECOVERY_INTR, &mddev->recovery))
			return false;
		flush_deferred_bios(conf);
		md_wakeup_thread(mddev->thread);
		wait_event_timeout(conf->reb_win_wait,
				   raidkm_dcl_pop_room(conf, firstg, lastg) ||
				   test_bit(MD_RECOVERY_INTR, &mddev->recovery),
				   HZ / 10);
		if (!warned && time_after(jiffies, t0 + 30 * HZ)) {
			/* a stripe that never finishes would hang md's own
			 * checkpoint too; say which address we are stuck behind */
			pr_warn("md/raid:%s: declustered: population has waited 30s to issue sector %llu; oldest unfinished is %llu\n",
				mdname(mddev), (unsigned long long)last,
				(unsigned long long)atomic64_read(&conf->reb_mark));
			warned = true;
		}
	}
	return true;
}

/*
 * Claim @did sectors of rows the row engine has put on their spare columns
 * (whole rows from @sector_nr, a band's or the window's finished prefix):
 * md is told first, then the granules go to the prefix mark, as in the
 * stripe path's completion.  @admit: wait for room in the mark's window
 * first (the band admits its range before it starts).  false: the pass was
 * interrupted during that wait and nothing was claimed.
 */
static bool raidkm_dcl_pop_claim(struct mddev *mddev, sector_t sector_nr,
				 sector_t did, bool admit)
{
	struct r5conf *conf = mddev->private;
	sector_t s;

	if (admit && !raidkm_dcl_pop_admit(conf, sector_nr,
					   sector_nr + did - 1))
		return false;
	raidkm_done_sync(mddev, did, 1);
	for (s = 0; s < did; s += RAID5_STRIPE_SECTORS(conf))
		raidkm_dcl_pop_done(conf, sector_nr + s);
	raidkm_dcl_maybe_checkpoint(conf);
	atomic64_add(div_u64(did, conf->chunk_sectors),
		     &conf->dcl_row_pop_rows);
	return true;
}

/* Declustered Phase 3/3b: one address of the population pass
 * (notes/declustered-population-design.md §4).  Rides a REQUESTED sync;
 * md_do_sync drives sector_nr over dev_sectors.  Per address: if some group
 * column's write-chain traverses the armed disk X in this row (X's own
 * data/parity slot, or another assignment's spare content X was holding),
 * issue that ONE group's stripe as a sync stripe — at most one chain
 * traverses X (vertex-disjointness), so it is still one stripe per row.
 * handle_parity_checks6 reconstructs the chain-root slot and the WRITE-side
 * chained redirect lands it on the live endpoint; completion advances the
 * prefix mark (hook at the md_done_sync site).  Content-free rows (X at an
 * unassigned spare column or on a spare-only cycle) are skipped, but their
 * granules still feed the prefix mark. */
static sector_t raidkm_dcl_populate_request(struct mddev *mddev,
					    sector_t sector_nr, int *skipped)
{
	struct r5conf *conf = mddev->private;
	struct dcl_geom *ge = conf->dcl;
	struct stripe_head *sh;
	sector_t row = sector_nr;
	u64 mark = (u64)atomic64_read(&conf->reb_mark);
	/* md_do_sync hands out contiguous addresses within a pass (j += what
	 * we returned) and always ends one with sync_request(max_sectors),
	 * which resets reb_next: a mismatch means this call STARTS a pass */
	bool pass_start = conf->reb_next != (u64)sector_nr;
	bool row_engine = READ_ONCE(conf->dcl_row_rebuild);
	unsigned int win;
	sector_t ret;
	int root, pop, X;

	/* A pass that starts while population is paused IS the retry — an
	 * explicit repair, or the resume at assemble: lift the pause now, so a
	 * pass interrupted after the once-failed address reconstructs is picked
	 * up again by raid5d.  Still failing: handle_failed_sync pauses again. */
	if (pass_start && READ_ONCE(conf->reb_pop_stuck)) {
		WRITE_ONCE(conf->reb_pop_stuck, false);
		WRITE_ONCE(conf->reb_fail_sector, U64_MAX);
	}

	/*
	 * One load of reb_pop for the whole call: raid5_sync_request() checked
	 * it, but a retire (sysfs, raid5d's rescue) can store -1 under a
	 * running pass, and re-loading it to index reb[] would read reb[-1].
	 * An assignment that is gone ends the pass; the finish path then has
	 * nothing to flip.
	 */
	pop = READ_ONCE(conf->reb_pop);
	if (pop < 0 || pop >= READ_ONCE(conf->nreb) ||
	    READ_ONCE(conf->reb[pop].state) != RKDCL_ASSIGN_POPULATING) {
		*skipped = 1;
		ret = mddev->dev_sectors - sector_nr;
		goto out;
	}
	X = READ_ONCE(conf->reb[pop].disk);

	/* resume fast-forward: everything below the restored mark is done */
	if (sector_nr + RAID5_STRIPE_SECTORS(conf) <= mark) {
		*skipped = 1;
		ret = mark - sector_nr;
		goto out;
	}

	/*
	 * A pass that STARTS above the mark can never move it: the oldest
	 * unfinished address lies below the start, nothing below the start is
	 * issued again, and md cannot go back.  md starts a repair at
	 * resync_min — a leftover sync_min, or curr_resync_completed after an
	 * interrupted pass, which can be past an address that failed.  Waiting
	 * would hang raidkm_dcl_pop_admit(); feeding the gap would publish spare
	 * blocks nobody wrote.  End the pass at once instead: a pass that
	 * COMPLETES, unlike an interrupted one, makes md reset resync_min to 0,
	 * and the next pass fast-forwards to the mark from there.
	 *
	 * Against the mark itself, so no unfinished address can hide below the
	 * start.  md_done_sync() runs just before raidkm_dcl_pop_done() in the
	 * completion path, so the mark can briefly trail a drained pass — that
	 * only ever costs one quick extra pass, never a hang.  Only at pass
	 * start: mid-pass, addresses above a failure are normal (the sync thread
	 * runs up to a window ahead of the failing stripe).
	 */
	if (pass_start && sector_nr > mark) {
		pr_info_ratelimited("md/raid:%s: declustered: population pass starts at sector %llu, past its mark %llu; ending it so the next pass restarts from the mark\n",
				    mdname(mddev), (unsigned long long)sector_nr,
				    (unsigned long long)mark);
		*skipped = 1;
		ret = mddev->dev_sectors - sector_nr;
		goto out;
	}

	/*
	 * rk_dcl_row_rebuild: rebuild whole rows through the row engine, so
	 * each spare column takes one chunk-sized write per row instead of a
	 * stripe write per RAID5_STRIPE_SIZE granule (§H4).  With
	 * rk_row_rebuild_window > 0 (the default) that is the classic
	 * rebuild's look-ahead window: the workers keep taking rows ahead of
	 * md's cursor instead of waiting at every band for its slowest row,
	 * and a busy row is tried again rather than ending the band
	 * (raidkm_row_rebuild_win_worker).  Measured on 12 x 16 GiB NVMe
	 * under 4 x 1 MiB sequential readers: 274-416 MiB/s against the
	 * bands' 162-231 at 16-48 workers.  With 0, synchronous bands.
	 *
	 * Only on the chunk grid, and before the content-free check: an empty
	 * row is one the workers finish at once, and a call that went around
	 * the window would drain it.  A row the engine declines (busy stripes,
	 * a source it could not verify, a chain with no live endpoint) falls
	 * through to the stripe path below, which is also what carries the
	 * unreconstructable-address pause.
	 */
	win = row_engine ? raidkm_row_win_size(conf) : 0;
	if (!win)
		raidkm_row_win_drain(conf, conf->row_rb);
	if (row_engine && !(sector_nr % conf->chunk_sectors) &&
	    sector_nr + conf->chunk_sectors <= mddev->dev_sectors) {
		unsigned long started;
		sector_t did;

		raidkm_row_rb_pace_wait(mddev);
		started = jiffies;
		did = win ? raidkm_row_rebuild_window(mddev, sector_nr,
					mddev->dev_sectors, NULL, -1, X,
					(int)ge->k, 0, win) :
			    raidkm_dcl_rebuild_band(mddev, sector_nr,
					mddev->dev_sectors, X);
		if (did) {
			if (!raidkm_dcl_pop_claim(mddev, sector_nr, did,
						  win != 0)) {
				/* interrupted: the window had already handed
				 * these rows over; the next pass does them
				 * again */
				u64 n = div_u64(did, conf->chunk_sectors);

				atomic64_sub(n, &conf->row_rebuild_done);
				atomic64_add(n, &conf->row_rebuild_unclaimed);
				return 0;
			}
			raidkm_row_rb_pace(mddev, did, started);
			ret = did;
			goto out;
		}
		/* this row goes to the stripe path */
		atomic64_inc(&conf->dcl_row_pop_declined);
	}

	sector_div(row, conf->chunk_sectors);
	root = raidkm_dcl_chain_root(conf, row, X);
	if (root < 0) {
		/* No chain traverses X in this row — nothing to rebuild.
		 * Feed the skipped granules to the prefix mark and advance
		 * to the end of the row in one step. */
		sector_t row_end = (row + 1) * conf->chunk_sectors;
		sector_t sk = min_t(sector_t, row_end, mddev->dev_sectors) -
			      sector_nr;
		sector_t s;

		/* the whole row is fed to the mark below: admit it as a range */
		if (!raidkm_dcl_pop_admit(conf, sector_nr, sector_nr + sk - 1))
			return 0;
		for (s = 0; s < sk; s += RAID5_STRIPE_SECTORS(conf))
			raidkm_dcl_pop_done(conf, sector_nr + s);
		raidkm_dcl_maybe_checkpoint(conf);
		*skipped = 1;
		ret = sk;
		goto out;
	}

	if (!raidkm_dcl_pop_admit(conf, sector_nr, sector_nr))
		return 0;
	sh = raid5_get_active_stripe(conf, NULL, sector_nr,
				     root / (int)ge->g, 0);
	set_bit(STRIPE_SYNC_REQUESTED, &sh->state);
	set_bit(STRIPE_HANDLE, &sh->state);
	raid5_release_stripe(sh);
	raidkm_dcl_maybe_checkpoint(conf);
	ret = RAID5_STRIPE_SECTORS(conf);
out:
	conf->reb_next = (u64)sector_nr + ret;	/* where md's next call lands */
	return ret;
}

/* Declustered: retire ALL spare assignments — the §5-safe escape hatch.
 * Parity is always consistent with logical content, so turning the
 * redirect off makes every assigned X-slot a plain failed-decodable slot;
 * any surviving replacement then rebuilds by the validated decode leg and
 * auto-arm re-populates still-missing disks.  Under a full quiesce,
 * journal-FIRST (strict): on journal failure everything is restored inside
 * the quiesce and the caller retries later (raid5d straggler rescue).
 * Callers must NOT already hold the quiesce.  mddev-locked or sync-thread
 * context (blocking OK). */
/* Scrub a vacated reb[] entry.  STATE FIRST: the lock-free readers that
 * pre-check state (raid5d's COPYING nudge) must never pair a still-COPYING
 * state with an already-scrubbed disk of -1 (conf->disks[-1] is an OOB
 * read); a reader that instead matches the old disk and then reads state
 * NONE simply stops redirecting — the desired post-retire behaviour. */
static void rkdcl_reb_scrub(struct rkdcl_reb *r)
{
	WRITE_ONCE(r->state, RKDCL_ASSIGN_NONE);
	smp_wmb();		/* state visible before the ids vanish */
	r->disk  = -1;
	r->spare = -1;
}

static int raidkm_dcl_retire_all(struct mddev *mddev, const char *why)
{
	struct r5conf *conf = mddev->private;
	int saved_nreb, saved_pop;
	int i, err;

	mutex_lock(&conf->dcl_retire_mutex);
	saved_nreb = conf->nreb;
	saved_pop = conf->reb_pop;
	if (!saved_nreb) {
		mutex_unlock(&conf->dcl_retire_mutex);
		return 0;
	}
	raid5_quiesce(mddev, 1);
	/* shrink-first: entries above nreb are untouched, so the failure
	 * path can restore by just re-widening the count.  mddev->lock
	 * keeps the sysfs show from printing a torn view. */
	spin_lock(&mddev->lock);
	conf->nreb = 0;
	WRITE_ONCE(conf->reb_pop, -1);
	spin_unlock(&mddev->lock);
	err = raidkm_dcl_journal_write(conf, true);
	spin_lock(&mddev->lock);
	if (err) {	/* journal must land before the map moves; restore
			 * INSIDE the quiesce so no I/O sees the NONE window */
		conf->nreb = saved_nreb;
		WRITE_ONCE(conf->reb_pop, saved_pop);
	} else {
		/* scrub the retired entries: a later arm's publication
		 * window must never expose a stale POPULATED entry */
		for (i = 0; i < saved_nreb; i++)
			rkdcl_reb_scrub(&conf->reb[i]);
	}
	spin_unlock(&mddev->lock);
	raid5_quiesce(mddev, 0);
	mutex_unlock(&conf->dcl_retire_mutex);
	if (!err)
		pr_info("md/raid:%s: declustered: %d spare assignment(s) retired (%s)\n",
			mdname(mddev), saved_nreb, why);
	else
		pr_warn("md/raid:%s: declustered: retire (%s) journal failed (%d); will retry\n",
			mdname(mddev), why, err);
	return err;
}

/* Retire exactly ONE assignment — the copied one — keeping every other
 * assignment (and its populated spare content) intact.  Safe ONLY when
 * nothing can ever trust un-copied bytes on the slot's device:
 *
 *   - the copy COMPLETED: R holds the slot's FULL role content, hosted
 *     chains included, because the copy sources every row via
 *     raidkm_dcl_chain_root (another assignment's chain stopping at the
 *     now-live R finds its content there); or
 *   - the replacement is GONE: a chain stopping at a dead endpoint
 *     decodes via parity (consistent with logical content throughout).
 *
 * A PARTIAL-copy abort with R still present must retire-all instead: the
 * follow-up decode RECOVER rebuilds only X's own group columns, never the
 * spare content X hosts for other assignments, so a surviving assignment's
 * chain would read garbage from R once its recovery_offset sweeps past.
 *
 * Same discipline as retire_all: full quiesce (no lock-free reb[] reader
 * in flight), journal-first strict quorum (a stale lower-gen survivor
 * elected later would resurrect the retired assignment and redirect the
 * now-live slot to a stale spare), restore inside the quiesce on journal
 * failure.  The array is compacted under the quiesce; the vacated tail
 * entry is scrubbed so a later arm's publication window never exposes it. */
static int raidkm_dcl_retire_one(struct mddev *mddev, int disk,
				 const char *why)
{
	struct r5conf *conf = mddev->private;
	struct rkdcl_reb saved;
	int saved_pop, remain;
	int idx, i, err;

	/* Retire BY DISK and revalidate under the mutex: the callers'
	 * trigger checks (sync thread, rescue worker) are lock-free and can
	 * both fire for the same completion/loss — the loser must find the
	 * entry already gone and no-op, never compact a second time or hit
	 * the entry that shifted into a stale index. */
	mutex_lock(&conf->dcl_retire_mutex);
	for (idx = 0; idx < conf->nreb; idx++)
		if (conf->reb[idx].disk == disk &&
		    conf->reb[idx].state == RKDCL_ASSIGN_COPYING)
			break;
	if (idx == conf->nreb) {
		mutex_unlock(&conf->dcl_retire_mutex);
		return 0;		/* already retired (lost the race) */
	}
	saved = conf->reb[idx];
	saved_pop = conf->reb_pop;
	raid5_quiesce(mddev, 1);
	/* compact under the quiesce + mddev->lock (stripe-path readers are
	 * drained; the sysfs show and raid5d's lock-free pre-checks see
	 * either the old or the new consistent view, never a torn one) */
	spin_lock(&mddev->lock);
	for (i = idx; i < conf->nreb - 1; i++)
		conf->reb[i] = conf->reb[i + 1];
	conf->nreb--;
	rkdcl_reb_scrub(&conf->reb[conf->nreb]);
	WRITE_ONCE(conf->reb_pop, -1);
	spin_unlock(&mddev->lock);
	err = raidkm_dcl_journal_write(conf, true);
	spin_lock(&mddev->lock);
	if (err) {
		for (i = conf->nreb; i > idx; i--)
			conf->reb[i] = conf->reb[i - 1];
		conf->reb[idx] = saved;
		conf->nreb++;
		WRITE_ONCE(conf->reb_pop, saved_pop);
	}
	remain = conf->nreb;	/* captured before the quiesce drops: an
				 * auto-arm can bump nreb the moment I/O
				 * resumes and the log (which the gates
				 * parse) must match the journaled state */
	spin_unlock(&mddev->lock);
	raid5_quiesce(mddev, 0);
	mutex_unlock(&conf->dcl_retire_mutex);
	if (!err)
		pr_info("md/raid:%s: declustered: spare assignment retired for disk %d (%s; %d assignment(s) remain)\n",
			mdname(mddev), saved.disk, why, remain);
	else
		pr_warn("md/raid:%s: declustered: retire of disk %d (%s) journal failed (%d); will retry\n",
			mdname(mddev), saved.disk, why, err);
	return err;
}

/* Phase-4 COPYING rescue (queued by raid5d, which itself must never
 * quiesce — it is the thread that drains stripes).  Two conditions need a
 * retire that no sync pass can deliver: the replacement is absent/Faulty
 * (md will never start another RECOVER, so copy_request's own retire is
 * unreachable — the array would wedge COPYING with --add -EBUSY forever),
 * and a completed copy whose retire journal failed (the completion branch
 * ran; nothing else will).  Re-validates under mddev_lock; a lost trylock
 * just waits for raid5d to re-queue. */
static void raidkm_dcl_rescue_worker(struct work_struct *work)
{
	struct r5conf *conf =
		container_of(work, struct r5conf, dcl_rescue_work);
	struct mddev *mddev = conf->mddev;
	int pop;

	if (!mddev_trylock(mddev))
		return;
	/* single snapshot + bounds: a concurrent retire stores reb_pop=-1
	 * and compacts — a stale index must never be dereferenced (bound by
	 * the allocation size s; retire_one revalidates BY DISK anyway) */
	pop = READ_ONCE(conf->reb_pop);
	if (pop >= 0 && pop < (int)conf->dcl->s &&
	    READ_ONCE(conf->reb[pop].state) == RKDCL_ASSIGN_COPYING) {
		int X = READ_ONCE(conf->reb[pop].disk);
		struct md_rdev *rdev = (X >= 0 && X < conf->raid_disks) ?
			conf->disks[X].rdev : NULL;

		/* both shapes are retire-ONE-safe (see raidkm_dcl_retire_one):
		 * an absent replacement is a dead endpoint (decode), a
		 * complete copy holds the full role content */
		if (X < 0 || X >= conf->raid_disks)
			;		/* torn read mid-retire: nothing to do */
		else if (!rdev || test_bit(Faulty, &rdev->flags))
			raidkm_dcl_retire_one(mddev, X,
					      "replacement absent mid-copy");
		else if ((u64)atomic64_read(&conf->reb_mark) >=
			 mddev->dev_sectors)
			raidkm_dcl_retire_one(mddev, X,
					      "copy complete (deferred retire)");
	}
	mddev_unlock(mddev);
}

/* Declustered Phase 4: one BAND of the copy-from-spare rebalance
 * (notes/declustered-rebalance-copy-design.md).  Rides the stock RECOVER md
 * starts for the freshly-added replacement R at slot X; this branch replaces
 * the per-stripe decode with a straight copy of X's already-populated content
 * from the per-row chain endpoint (raidkm_dcl_copy_src — the rotating spare
 * column when X's is the only assignment) into R.  Correctness model B (per-band
 * quiesce + offset-split, no mirror): the band is copied under a raid5_quiesce
 * so no user I/O races the mark advance; the journaled mark is then the
 * offset-split point (row < mark -> R, >= mark -> spare) for user I/O between
 * bands.  Returns *skipped=1 bands (raw sync bios, no stripes / recovery_active
 * dance); md advances curr_resync + R's recovery_offset so spare_active marks
 * R In_sync at the end.
 *
 * A row whose chain endpoint is gone (a second member failed while X was
 * POPULATED, and it hosts X's content in this row) or does not read is
 * DECODED from its group (raidkm_dcl_copy_decode) and the copy goes on: the
 * array still has the redundancy to do that, and abandoning the whole copy
 * for it would throw every other row's cheap copy away for a full decode
 * rebuild.  Only a row that neither reads nor decodes aborts the band.
 *
 * PARALLEL: the band's chunk-copies are pulled off an atomic row cursor by a
 * small pool of unbound workers, each doing blocking sync_page_io read+write
 * on its own chunk buffer — queue depth == pool size with none of the
 * submit-from-endio complexity.  rdevs are stable for the whole pass:
 * remove_and_add_spares is excluded while MD_RECOVERY_RUNNING is set. */
#define RKDCL_COPY_BAND_SECTORS	(64 * 1024 * 2)		/* 64 MiB per band */
#define RKDCL_COPY_WORKERS	16

/* Phase-4 copy CRC migration: the raw chunk copy bypasses the stripe write
 * path that stores CRCs, so move each copied block's stored CRC from the
 * SOURCE disk's key — the per-row chain endpoint the bytes were read from
 * (raidkm_dcl_copy_src; the rotating spare in the single-assignment case)
 * — to the replacement's (slot X) key alongside the bytes.  MIGRATE, never recompute: recomputing from the copied bytes would
 * bless a torn or silently-rotted copy, while the migrated CRC keeps
 * end-to-end integrity across the move — a corrupt spare block is copied
 * verbatim but its original CRC travels with it, so the first read of R
 * detects the mismatch and the established ReadError heal decodes the block
 * from parity (which the §5 invariant keeps consistent with logical
 * content).  Best-effort by design: an absent source slot (never written /
 * dropped store / rotted page) or a failed store just leaves R's slot to
 * the documented stale-slot backstop (false-mismatch -> confirmed heal
 * repairs), so migration never aborts a band.  A post-quiesce user write to
 * a migrated block supersedes any still-parked migration value in place
 * (raidkm_csum_store's pending protocol).  Sleepable context only (copy
 * worker / copy_request tail, inside the band quiesce); the shard mutex is
 * dropped before the store so its pending-cap throttle can never wait on a
 * worker that needs the mutex we hold. */
static void raidkm_dcl_csum_migrate(struct r5conf *conf, u64 row,
				    unsigned int sectors, int src, int dst)
{
	unsigned long blk0, nblk, i;

	if (!conf->csum)
		return;
	blk0 = raidkm_csum_blkidx(conf, row * conf->chunk_sectors);
	nblk = sectors >> RAID5_STRIPE_SHIFT(conf);
	for (i = 0; i < nblk; i++) {
		struct raidkm_csum_shard *s =
			raidkm_csum_shard_for(conf->csum, blk0 + i);
		bool present;
		u32 want;

		mutex_lock(&s->lock);
		present = raidkm_csum_expected(s, src, blk0 + i, &want);
		mutex_unlock(&s->lock);
		if (present)
			raidkm_csum_store(conf, dst, blk0 + i, want);
	}
}

struct rkdcl_copy_band {
	struct r5conf	*conf;
	struct md_rdev	*rdst;		/* replacement R at slot X	*/
	int		X;
	u64		row_end;	/* first chunk-row past the band */
	atomic64_t	next_row;	/* work cursor			*/
	atomic_t	error;		/* first error aborts the band	*/
};

/* Multi-assignment copy: the disk a copy row is sourced from.  R must
 * become a byte-exact stand-in for X's whole ROLE — its own group column
 * AND any spare content it hosts for OTHER assignments' chains (the
 * COPYING redirect already routes those chains to R below the mark, and
 * retire_one relies on them finding their content there).  So the source
 * is the live endpoint of the chain rooted at chain_root(row, X):
 * X's own column when it is a group column, the hosting assignment's
 * content otherwise.  Rows the band processes are >= the mark, so the
 * COPYING hop at X always continues spare-ward — the walk can never
 * resolve to R itself.  Returns -1 for a content-free row (X holds an
 * unassigned spare column / spare-only cycle: R holds nothing there and
 * nothing ever reads it).  Single-assignment reduces to the old
 * spare_disk(row) exactly.
 *
 * Returns -1 for a content-free row (skip), -EIO if the walk resolved to
 * X itself — impossible while the band-rows >= mark contract holds, and
 * copying R onto itself would silently bless garbage, so the caller must
 * treat it as a band error, never a success. */
static int raidkm_dcl_copy_src(struct r5conf *conf, u64 row, int X)
{
	int root = raidkm_dcl_chain_root(conf, row, X);
	int src;

	if (root < 0)
		return -1;
	src = raidkm_dcl_redirect(conf,
				  dcl_disk(conf->dcl, row, (u32)root),
				  row, false);
	if (WARN_ON_ONCE(src == X))
		return -EIO;
	return src;
}

/* Scratch for decoding copy rows whose source is gone: k chunk buffers and a
 * row-read descriptor, built on the first such row and kept for the rest of
 * the worker's band (most bands never need it). */
struct rkdcl_copy_dec {
	struct raidkm_row_read	*rr;
	struct page		**pg;
	int			k, order;
};

static void raidkm_dcl_copy_dec_free(struct rkdcl_copy_dec *dec)
{
	int i;

	if (dec->pg)
		for (i = 0; i < dec->k; i++)
			if (dec->pg[i])
				__free_pages(dec->pg[i], dec->order);
	kfree(dec->pg);
	kfree(dec->rr);
	memset(dec, 0, sizeof(*dec));
}

static int raidkm_dcl_copy_dec_get(struct rkdcl_copy_dec *dec, int k, int order)
{
	int i;

	if (dec->rr)
		return 0;
	/* GFP_NOIO: the band runs with the array quiesced, so reclaim must
	 * not write back through it */
	dec->rr = kzalloc(struct_size(dec->rr, src, k), GFP_NOIO);
	dec->pg = kcalloc(k, sizeof(*dec->pg), GFP_NOIO);
	dec->k = k;
	dec->order = order;
	if (!dec->rr || !dec->pg)
		goto fail;
	for (i = 0; i < k; i++) {
		dec->pg[i] = alloc_pages(GFP_NOIO | __GFP_NOWARN, order);
		if (!dec->pg[i])
			goto fail;
	}
	return 0;
fail:
	raidkm_dcl_copy_dec_free(dec);
	return -ENOMEM;
}

/*
 * A copy row whose source -- the live endpoint of X's chain -- is gone: a
 * second failure landed on the disk hosting that content, or its read failed.
 * The content is still in its group's parity, so decode it from k surviving
 * columns into @out instead of abandoning the copy: R ends up byte-identical
 * either way.  Sources are picked the way raidkm_dcl_rebuild_chunk() picks
 * them (slot order, data rows only for a parity target).  With native
 * checksums the survivors are verified before the decode and the result
 * after it, against the CRCs recorded for @sd -- the bytes R is meant to
 * receive.  0 = @len bytes in @out; nonzero = the band must abort.
 */
static int raidkm_dcl_copy_decode(struct r5conf *conf,
				  struct rkdcl_copy_dec *dec, u64 row, int X,
				  int sd, void *out, unsigned int len)
{
	struct dcl_geom *ge = conf->dcl;
	int k = (int)ge->k, g = (int)ge->g;
	sector_t asect = row * conf->chunk_sectors;
	unsigned int clen = round_down(len, RAID5_STRIPE_SIZE(conf));
	struct raidkm_row_read *rr;
	int root, group, tslot, i, nsrc = 0, err;

	root = raidkm_dcl_chain_root(conf, row, X);
	if (root < 0)
		return -EIO;
	err = raidkm_dcl_copy_dec_get(dec, k,
				      get_order(conf->chunk_sectors << 9));
	if (err)
		return err;
	group = root / g;
	tslot = root % g;

	rr = dec->rr;
	rr->k = k;
	rr->m = (int)ge->m;
	rr->target = tslot;
	rr->asect = asect;
	rr->len = len;
	rr->out_addr = out;

	for (i = 0; i < g && nsrc < k; i++) {
		struct md_rdev *rdev;
		bool ok;
		int disk;

		if (i == tslot)
			continue;
		if (tslot >= k && i >= k)
			continue;	/* parity target: data rows only */
		disk = raidkm_dcl_redirect(conf,
					   dcl_disk(ge, row, (u32)(group * g + i)),
					   row, false);
		if (disk < 0 || disk >= conf->raid_disks || disk == X ||
		    disk == sd)
			continue;
		rdev = conf->disks[disk].rdev;
		if (!rdev || test_bit(Faulty, &rdev->flags) ||
		    !test_bit(In_sync, &rdev->flags) ||
		    rk_has_badblock(rdev, asect, len >> 9))
			continue;
		atomic_inc(&rdev->nr_pending);
		ok = sync_page_io(rdev, asect, len, dec->pg[nsrc],
				  REQ_OP_READ, false);
		rdev_dec_pending(rdev, conf->mddev);
		if (!ok)
			continue;	/* another column may still serve */
		rr->src[nsrc].row = i;
		rr->src[nsrc].member = disk;
		rr->src[nsrc].addr = page_address(dec->pg[nsrc]);
		nsrc++;
	}
	if (nsrc < k)
		return -EIO;		/* more than m of the group gone */

	for (i = 0; i < k; i++) {
		err = raidkm_row_csum_check(conf, rr->src[i].member, asect,
					    rr->src[i].addr, clen);
		if (err)
			return err;
	}
	err = raidkm_row_decode(rr);
	if (err)
		return err;
	return raidkm_row_csum_check(conf, sd, asect, out, clen);
}

struct rkdcl_copy_worker {
	struct work_struct	work;
	struct rkdcl_copy_band	*band;
	struct page		*pg;	/* one chunk buffer		*/
};

static void raidkm_dcl_copy_worker(struct work_struct *work)
{
	struct rkdcl_copy_worker *w =
		container_of(work, struct rkdcl_copy_worker, work);
	struct rkdcl_copy_band *b = w->band;
	struct r5conf *conf = b->conf;
	unsigned int chunk_bytes = conf->chunk_sectors << 9;
	struct rkdcl_copy_dec dec = {};

	while (!atomic_read(&b->error)) {
		u64 row = (u64)atomic64_fetch_inc(&b->next_row);
		int sd;
		struct md_rdev *rsrc;

		if (row >= b->row_end)
			break;
		sd = raidkm_dcl_copy_src(conf, row, b->X);
		if (sd == -1)
			continue;	/* content-free row for X: R holds
					 * nothing here (never read) */
		if (sd < 0) {		/* -EIO: walk resolved to X (contract
					 * breach) — abort, never self-copy */
			atomic_set(&b->error, 1);
			break;
		}
		rsrc = conf->disks[sd].rdev;
		/* read the source chunk -- or, when the source is gone (a
		 * second failure on this row's chain endpoint) or its read
		 * fails, decode it from the group -- then write it to R
		 * (data-relative) */
		if (!rsrc || test_bit(Faulty, &rsrc->flags) ||
		    !sync_page_io(rsrc, row * conf->chunk_sectors, chunk_bytes,
				  w->pg, REQ_OP_READ, false)) {
			if (raidkm_dcl_copy_decode(conf, &dec, row, b->X, sd,
						   page_address(w->pg),
						   chunk_bytes)) {
				pr_warn("md/raid:%s: declustered: copy row %llu: source disk %d is gone and the row does not decode\n",
					mdname(conf->mddev),
					(unsigned long long)row, sd);
				atomic_set(&b->error, 1);
				break;
			}
			atomic64_inc(&conf->reb_copy_decoded);
		}
		if (!sync_page_io(b->rdst, row * conf->chunk_sectors,
				  chunk_bytes, w->pg,
				  REQ_OP_WRITE | REQ_SYNC, false)) {
			pr_warn("md/raid:%s: declustered: copy write error at row %llu (replacement %d)\n",
				mdname(conf->mddev),
				(unsigned long long)row, b->X);
			atomic_set(&b->error, 1);
			break;
		}
		/* native checksum: the block CRCs move with the bytes */
		raidkm_dcl_csum_migrate(conf, row, conf->chunk_sectors,
					sd, b->X);
	}
	raidkm_dcl_copy_dec_free(&dec);
}

static sector_t raidkm_dcl_copy_request(struct mddev *mddev,
					sector_t sector_nr, int *skipped)
{
	struct r5conf *conf = mddev->private;
	int X, pop;
	u64 mark;
	sector_t band_end;
	unsigned int chunk_bytes = conf->chunk_sectors << 9;
	int order = get_order(chunk_bytes);
	struct rkdcl_copy_band band;
	struct rkdcl_copy_worker wk[RKDCL_COPY_WORKERS];
	struct md_rdev *rdst;
	unsigned long t0 = jiffies;
	u64 row0 = sector_nr;
	int i, nwk = 0;

	/*
	 * PROGRESS CONTRACT: every nonzero return claims sectors that are
	 * durable on R (below the journaled mark).  Abort paths return 0 —
	 * md's no-progress convention — so md's cursor / R's
	 * recovery_offset can NEVER run ahead of the mark, and a resumed
	 * pass can never leave an uncopied gap below it, whatever md
	 * records at an INTR.
	 *
	 * The retire mutex is held for the whole band: it freezes reb[]
	 * for the workers' lock-free chain walks (raid5_quiesce drains
	 * stripes, not workqueue sync_page_io) and blocks the rescue
	 * worker's retire, whose own quiesce(1)/quiesce(0) pair would
	 * otherwise un-quiesce the array from under the band (conf->quiesce
	 * is a state machine, not a refcount).
	 */
	/* row map + snapshot metadata: R gets the whole region before its
	 * copy starts, as a stock recovery seeds its member (the flushes
	 * after this reach R too: every member that is not Faulty).  Not
	 * under the retire mutex: the snapshot checkpoint waits for I/O.
	 * Lock-free peek first (as the dispatch in sync_request): a pass
	 * the checks below abort copies nothing, and seeding it would
	 * repeat a whole region write + checkpoint on every re-nudge. */
	if (sector_nr == 0 && conf->rowmap) {
		struct md_rdev *r = NULL;

		pop = READ_ONCE(conf->reb_pop);
		if (pop >= 0 && pop < (int)conf->dcl->s &&
		    READ_ONCE(conf->reb[pop].state) == RKDCL_ASSIGN_COPYING) {
			/* bounded as in raidkm_dcl_rescue_worker(): a scrub
			 * (state NONE, then disk -1) can land between the two
			 * loads; a torn read skips the seed, and the check
			 * under the mutex below aborts the pass */
			int X = READ_ONCE(conf->reb[pop].disk);

			if (X >= 0 && X < conf->raid_disks)
				r = READ_ONCE(conf->disks[X].rdev);
		}
		if (r && !test_bit(Faulty, &r->flags))
			raidkm_rowmap_seed(conf);
	}

	mutex_lock(&conf->dcl_retire_mutex);
	/* revalidate under the mutex: the dispatch check in sync_request
	 * was lock-free and a retire can land in between (reb_pop then
	 * reads -1 → reb[-1] wild read without this) */
	pop = conf->reb_pop;
	if (pop < 0 || pop >= (int)conf->dcl->s ||
	    conf->reb[pop].state != RKDCL_ASSIGN_COPYING) {
		mutex_unlock(&conf->dcl_retire_mutex);
		set_bit(MD_RECOVERY_INTR, &mddev->recovery);
		*skipped = 1;
		return 0;
	}
	X = conf->reb[pop].disk;
	mark = (u64)atomic64_read(&conf->reb_mark);

	/* resume fast-forward: everything below the restored mark is copied */
	if (sector_nr + conf->chunk_sectors <= mark) {
		mutex_unlock(&conf->dcl_retire_mutex);
		*skipped = 1;
		return mark - sector_nr;
	}

	rdst = conf->disks[X].rdev;	/* the replacement R at slot X */
	if (!rdst || test_bit(Faulty, &rdst->flags)) {
		/* Replacement lost mid-copy: retire THIS assignment (§5-safe
		 * — X decodes via parity; below-mark spare may be stale but
		 * is never read once NONE; a dead endpoint is retire-ONE-safe
		 * so other assignments keep their populated spares) instead
		 * of livelocking on INTR re-nudges.  Journal failure keeps
		 * COPYING; raid5d's rescue retries. */
		mutex_unlock(&conf->dcl_retire_mutex);
		raidkm_dcl_retire_one(mddev, X, "replacement lost mid-copy");
		set_bit(MD_RECOVERY_INTR, &mddev->recovery);
		*skipped = 1;
		return 0;
	}

	band_end = min_t(sector_t, sector_nr + RKDCL_COPY_BAND_SECTORS,
			 mddev->dev_sectors);
	sector_div(row0, conf->chunk_sectors);
	band.conf = conf;
	band.rdst = rdst;
	band.X = X;
	band.row_end = (u64)band_end;
	sector_div(band.row_end, conf->chunk_sectors);
	/* workers copy whole chunks only; a partial tail (band_end ==
	 * dev_sectors not chunk-aligned) is copied below, clamped, so the
	 * rkdcl metadata block just past dev_sectors is never touched */
	atomic64_set(&band.next_row, row0);
	atomic_set(&band.error, 0);

	for (i = 0; i < RKDCL_COPY_WORKERS; i++) {
		wk[i].pg = alloc_pages(GFP_KERNEL | __GFP_NOWARN, order);
		if (!wk[i].pg)
			break;
		wk[i].band = &band;
		/* the workers live on this stack: flushed below before return */
		INIT_WORK_ONSTACK(&wk[i].work, raidkm_dcl_copy_worker);
		nwk++;
	}
	if (!nwk) {
		/* can't buffer even one chunk (huge chunk order or severe
		 * fragmentation): fall back to the validated decode leg
		 * rather than livelocking on retries.  Retire-ALL, not one:
		 * R survives with a partial copy, and the decode RECOVER
		 * never rebuilds hosted spare content (see retire_one). */
		mutex_unlock(&conf->dcl_retire_mutex);
		raidkm_dcl_retire_all(mddev, "copy buffers unavailable");
		set_bit(MD_RECOVERY_INTR, &mddev->recovery);
		*skipped = 1;
		return 0;
	}

	/* quiesce so no user I/O straddles the mark advance for this band */
	raid5_quiesce(mddev, 1);
	for (i = 0; i < nwk; i++)
		queue_work(system_unbound_wq, &wk[i].work);
	for (i = 0; i < nwk; i++) {
		flush_work(&wk[i].work);
		destroy_work_on_stack(&wk[i].work);
	}
	/* partial tail row (dev_sectors not chunk-aligned): clamped copy */
	if (!atomic_read(&band.error) &&
	    band.row_end * conf->chunk_sectors < (u64)band_end) {
		u64 row = band.row_end;
		int sd = raidkm_dcl_copy_src(conf, row, X);
		unsigned int tail_bytes =
			(band_end - row * conf->chunk_sectors) << 9;

		if (sd < -1)		/* -EIO contract breach: never
					 * self-copy (see copy_src) */
			atomic_set(&band.error, 1);
		if (sd >= 0) {
			struct md_rdev *rsrc = conf->disks[sd].rdev;
			struct rkdcl_copy_dec dec = {};
			bool got = true;

			/* the workers' read-or-decode, for the clamped row */
			if (!rsrc || test_bit(Faulty, &rsrc->flags) ||
			    !sync_page_io(rsrc, row * conf->chunk_sectors,
					  tail_bytes, wk[0].pg,
					  REQ_OP_READ, false)) {
				got = !raidkm_dcl_copy_decode(conf, &dec, row,
						X, sd, page_address(wk[0].pg),
						tail_bytes);
				if (got)
					atomic64_inc(&conf->reb_copy_decoded);
				raidkm_dcl_copy_dec_free(&dec);
			}
			if (!got ||
			    !sync_page_io(rdst, row * conf->chunk_sectors,
					  tail_bytes, wk[0].pg,
					  REQ_OP_WRITE | REQ_SYNC, false)) {
				pr_warn("md/raid:%s: declustered: copy tail-row %llu failed\n",
					mdname(mddev),
					(unsigned long long)row);
				atomic_set(&band.error, 1);
			} else {
				/* migrate the copied whole blocks' CRCs (a
				 * sub-4K remainder can't hold a CRC'd block) */
				raidkm_dcl_csum_migrate(conf, row,
					tail_bytes >> 9, sd, X);
			}
		}
	}
	if (!atomic_read(&band.error)) {
		/* the band's R writes are durable; advance the offset-split
		 * mark and journal it under the same quiesce (strict: the
		 * mark asserts R content below it is durable) */
		atomic64_set(&conf->reb_mark, band_end);
		conf->reb_journal_mark = band_end;
		if (raidkm_dcl_journal_write(conf, true)) {
			/* mark not durable: roll the runtime mark back so
			 * the offset-split never leads the journal, and
			 * make no progress claim */
			atomic64_set(&conf->reb_mark, mark);
			conf->reb_journal_mark = mark;
			atomic_set(&band.error, 1);
		}
	}
	raid5_quiesce(mddev, 0);
	mutex_unlock(&conf->dcl_retire_mutex);

	for (i = 0; i < nwk; i++)
		__free_pages(wk[i].pg, order);
	if (atomic_read(&band.error)) {
		/* persistent copy failure (a row that neither reads nor
		 * decodes, a write error on R, journal failure): fall back
		 * to the decode leg — retire
		 * (journal failure there keeps COPYING for raid5d's rescue
		 * to retry; either way no progress is claimed).  Retire-ALL,
		 * not one: R survives with a partial copy, and the decode
		 * RECOVER never rebuilds hosted spare content (retire_one). */
		raidkm_dcl_retire_all(mddev, "copy band failed");
		set_bit(MD_RECOVERY_INTR, &mddev->recovery);
		*skipped = 1;
		return 0;
	}

	/* honor the per-array sync_speed_max (the *skipped return bypasses
	 * md's own pacing): sleep off any excess over the cap */
	if (mddev->sync_speed_max > 0) {
		unsigned long min_jiff = msecs_to_jiffies(
			(unsigned long)(band_end - sector_nr) / 2 * 1000 /
			(unsigned long)mddev->sync_speed_max);
		unsigned long spent = jiffies - t0;

		if (spent < min_jiff &&
		    !test_bit(MD_RECOVERY_INTR, &mddev->recovery))
			schedule_timeout_interruptible(min_jiff - spent);
	}

	*skipped = 1;
	return band_end - sector_nr;
}

/*
 * Row rebuild (sysfs rk_row_rebuild): the member this recovery pass rebuilds
 * one chunk-aligned row at a time, or NULL when the pass must stay on the
 * stripe cache.  Only a genuine single-member recovery on a classic layout
 * qualifies; a resync, a check/repair, a replacement, a second missing member,
 * a declustered array, a log or PPL, a reshape, or a pass resumed below the
 * member's recovery_offset does not.  Whether a given chunk goes through a
 * band is decided at the chunk boundary (raid5_sync_request).
 */
static struct md_rdev *raidkm_row_rebuild_target(struct mddev *mddev,
						 sector_t sector_nr, int *tslot)
{
	struct r5conf *conf = mddev->private;
	struct md_rdev *target = NULL;
	int i, live = 0;

	if (!READ_ONCE(conf->row_rebuild) || conf->dcl ||
	    raid5_has_log(conf) || raid5_has_ppl(conf) ||
	    conf->reshape_progress != MaxSector || !conf->chunk_sectors ||
	    !test_bit(MD_RECOVERY_RECOVER, &mddev->recovery) ||
	    test_bit(MD_RECOVERY_REQUESTED, &mddev->recovery) ||
	    test_bit(MD_RECOVERY_SYNC, &mddev->recovery))
		return NULL;

	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rdev = conf->disks[i].rdev;

		if (conf->disks[i].replacement)
			return NULL;		/* v1: spares only */
		if (!rdev || test_bit(Faulty, &rdev->flags))
			continue;
		if (test_bit(In_sync, &rdev->flags)) {
			live++;
			continue;
		}
		if (target)
			return NULL;		/* one target only */
		target = rdev;
		*tslot = i;
	}
	if (!target || live != conf->raid_disks - 1 ||
	    target->recovery_offset > sector_nr)
		return NULL;
	return target;
}

/*
 * Row resync and check (sysfs rk_row_sync): may this pass run one
 * chunk-aligned row at a time (raidkm_row_sync_chunk)?  A resync, a check or
 * a repair of a classic layout with every member present and in sync; a
 * recovery is the row rebuild's (above), and a degraded array, a replacement,
 * a declustered array, a log or PPL, a reshape, or a chunk too large for half
 * the stripe cache stays on the stripe cache.
 * Asked at every sync step, so a member that fails under the pass takes the
 * rest of it there; each row looks at its members again.
 */
static bool raidkm_row_sync_pass(struct mddev *mddev)
{
	struct r5conf *conf = mddev->private;
	int i;

	if (!READ_ONCE(conf->row_sync) || !is_raidkm(conf) || conf->dcl ||
	    raid5_has_log(conf) || raid5_has_ppl(conf) ||
	    conf->reshape_progress != MaxSector || !conf->chunk_sectors ||
	    conf->raid_disks > RAIDKM_MAX_STRIPE_DISKS ||
	    mddev->degraded ||
	    /* a row in flight holds every stripe head of its chunk, and the
	     * pass leaves the writers half the cache (raidkm_row_rb_set_get):
	     * a chunk that does not fit twice stays on the stripe path */
	    2 * (conf->chunk_sectors / RAID5_STRIPE_SECTORS(conf)) >
		max(conf->min_nr_stripes, conf->max_nr_stripes) ||
	    !test_bit(MD_RECOVERY_SYNC, &mddev->recovery) ||
	    test_bit(MD_RECOVERY_RECOVER, &mddev->recovery) ||
	    test_bit(MD_RECOVERY_RESHAPE, &mddev->recovery))
		return false;

	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rdev = conf->disks[i].rdev;

		if (!rdev || conf->disks[i].replacement ||
		    test_bit(Faulty, &rdev->flags) ||
		    !test_bit(In_sync, &rdev->flags))
			return false;
	}
	return true;
}

/*
 * Will the array still be degraded after this recovery/resync?  With more
 * than one failed drive we may be rebuilding one while another stays faulty,
 * and the bitmap must then keep its dirty state (start_sync's `degraded`).
 */
static bool raidkm_still_degraded(struct r5conf *conf)
{
	int i;

	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rdev = conf->disks[i].rdev;

		if (!rdev || test_bit(Faulty, &rdev->flags))
			return true;
	}
	return false;
}

/*
 * How far the row engine may work ahead of md's cursor at @sector_nr.  A pass
 * the bitmap drives -- a resync after an unclean stop, a re-add -- covers the
 * dirty regions only, and md's cursor jumps over the rest (raid5_sync_request,
 * at its top).  The look-ahead window would otherwise run up to @win chunks
 * into a clean region behind every dirty one, read rows md is about to skip,
 * and have that work drained away.  So it stops where the dirty run the cursor
 * is in stops, as the stripe path's window does.  start_sync() with
 * degraded=true changes no bitmap state.
 */
static sector_t raidkm_row_bitmap_run_end(struct mddev *mddev,
					  sector_t sector_nr,
					  sector_t max_sector,
					  unsigned int win)
{
	struct r5conf *conf = mddev->private;
	sector_t s = sector_nr, blocks, end;

	if (!mddev->bitmap || conf->fullsync || conf->csum_nobitmap ||
	    test_bit(MD_RECOVERY_REQUESTED, &mddev->recovery))
		return max_sector;
	end = min(max_sector, sector_nr + (sector_t)win * conf->chunk_sectors);
	/*
	 * A sync step moves the cursor a chunk or a few, so what the last
	 * step scanned is kept: [row_bm_from, row_bm_to) was dirty, and
	 * row_bm_clean says a clean region starts at row_bm_to.  A region
	 * ahead of the cursor does not come clean under a pass, and one that
	 * turned dirty is found when the cursor reaches it.  Forgotten when
	 * the cursor leaves the range and when the pass ends.
	 */
	if (sector_nr >= conf->row_bm_from && sector_nr < conf->row_bm_to) {
		if (conf->row_bm_clean)
			return conf->row_bm_to;
		s = conf->row_bm_to;
	} else {
		conf->row_bm_from = sector_nr;
	}
	conf->row_bm_clean = false;
	while (s < end) {
		if (!mddev->bitmap_ops->start_sync(mddev, s, &blocks, true)) {
			conf->row_bm_clean = true;
			break;
		}
		s += max_t(sector_t, blocks, RAID5_STRIPE_SECTORS(conf));
	}
	conf->row_bm_to = s;
	return conf->row_bm_clean ? s : max_sector;
}

/*
 * The row map skipped [s, s + n): rows that need no pass.  md's bitmap learns
 * that a region is in sync only from start_sync() and the end_sync() that
 * follows (cond_end_sync, close_sync at the end of the pass), so a bitmap
 * chunk made of skipped rows only kept its NEEDED bit for good: a new array
 * stayed all dirty, and every resync after an unclean stop covered every
 * written row.  Tell the bitmap, as the stripe path does for each stripe it
 * syncs: with the array staying degraded start_sync() keeps the bit.  A chunk
 * the skip only partly covers is synced in its other rows anyway (start_sync
 * still reports it as needing a sync).  Not for check, which clears nothing.
 */
static void raidkm_rowmap_bitmap_skipped(struct mddev *mddev, sector_t s,
					 sector_t n)
{
	struct r5conf *conf = mddev->private;
	sector_t end = s + n, blocks;
	bool degraded;

	if (!mddev->bitmap || test_bit(MD_RECOVERY_CHECK, &mddev->recovery))
		return;
	degraded = raidkm_still_degraded(conf);
	while (s < end) {
		mddev->bitmap_ops->start_sync(mddev, s, &blocks, degraded);
		s += max_t(sector_t, blocks, RAID5_STRIPE_SECTORS(conf));
	}
}

static sector_t raid5_sync_request(struct mddev *mddev, sector_t sector_nr,
				   sector_t max_sector, int *skipped)
{
	struct r5conf *conf = mddev->private;
	struct stripe_head *sh;
	sector_t sync_blocks;
	bool still_degraded = false;
	int submitted;
	sector_t win_sector, win_end;
	struct md_rdev *row_target;
	unsigned int row_win;
	bool row_sync;
	int tslot = -1;

	/*
	 * No sync pass touches a stripe while a full-row write is in flight:
	 * the row write bypasses the stripe cache, so a resync or check
	 * reading the row under it would see some members old and some new,
	 * and a resync would then "repair" the parity from that mix.  Row
	 * writes decline once MD_RECOVERY_RUNNING is set; here the pass waits
	 * out the ones already issued (raidkm_row_write_prep: its count, then
	 * the flag; here the flag was set before the thread ran, then the
	 * count).  Free when none are in flight.
	 */
	smp_mb();
	wait_event(conf->row_write_wait, !atomic_read(&conf->row_writes));

	/*
	 * raid_km redesign: m > 2 resync/scrub goes through the synchronous
	 * ISA-L verify+repair path in handle_parity_checks6 / ops_run_check_pq
	 * (re-encode each parity from data, compare, repair).  A *degraded*
	 * m > 2 array is handled too: the fill path reconstructs any missing
	 * data slot via the gf_invert_matrix decode (Phase 6) before the
	 * verify runs, and ops_run_check_pq skips parity on failed disks.
	 */

	if (sector_nr >= max_sector) {
		/* just being told to finish up .. nothing much to do */
		int cpop, cst;
#ifdef RAIDKM_MD_INTR_REPAIR_SETS_OFFSET
		bool pop_intr_clean = false;
#endif

		raidkm_rowmap_pass_end(mddev, max_sector);

		raidkm_row_rb_set_free(conf);	/* this pass's rebuild buffers */
		conf->row_bm_from = conf->row_bm_to = 0;	/* and its bitmap look-ahead */

		if (test_bit(MD_RECOVERY_RESHAPE, &mddev->recovery)) {
			end_reshape(conf);
			return 0;
		}

		/* Declustered population finish: md_do_sync has drained
		 * recovery_active, so every issued stripe (and its spare
		 * write) is complete.  On a full pass the prefix mark covers
		 * the device -> flip to POPULATED (redirect becomes
		 * unconditional; redundancy is restored).  On an interrupted
		 * pass just checkpoint the mark; assembly/next-repair resumes
		 * from it. */
		/* single snapshot + bounds on the in-flight index: a
		 * concurrent rescue retire stores reb_pop = -1 (the reb[-1]
		 * wild-read class); retire_one revalidates by disk anyway */
		cpop = -1;
		cst = RKDCL_ASSIGN_NONE;
		if (conf->dcl) {
			cpop = READ_ONCE(conf->reb_pop);
			if (cpop >= 0 && cpop < (int)conf->dcl->s)
				cst = READ_ONCE(conf->reb[cpop].state);
			else
				cpop = -1;
		}
		if (cst == RKDCL_ASSIGN_COPYING) {
			/* Phase-4 copy finish: the copy rides md's RECOVER for
			 * R.  On a FULL RECOVER pass retire the assignment
			 * (redirect off — R serves slot X natively; the copy
			 * changed no logical content, §5-safe); md's reap then
			 * calls spare_active -> R In_sync, degraded--.  Only a
			 * genuine RECOVER may retire (a check/resync that ran
			 * concurrently never advanced R).  Retire journal
			 * failure keeps COPYING — raid5d's rescue retries.
			 * On an interrupt just checkpoint the mark. */
			u64 mark = (u64)atomic64_read(&conf->reb_mark);
			int rd = READ_ONCE(conf->reb[cpop].disk);

			if (!test_bit(MD_RECOVERY_INTR, &mddev->recovery) &&
			    test_bit(MD_RECOVERY_RECOVER, &mddev->recovery) &&
			    mark >= mddev->dev_sectors && rd >= 0) {
				if (!raidkm_dcl_retire_one(mddev, rd,
							   "copy complete"))
					pr_info("md/raid:%s: declustered: copy of disk %d COMPLETE — replacement rebuilt (%lld row(s) decoded: source gone)\n",
						mdname(mddev), rd,
						(long long)atomic64_read(&conf->reb_copy_decoded));
			} else {
				raidkm_dcl_journal_write(conf, false);
			}
		} else if (cpop >= 0 && cst == RKDCL_ASSIGN_POPULATING &&
		    test_bit(MD_RECOVERY_REQUESTED, &mddev->recovery)) {
			u64 mark = (u64)atomic64_read(&conf->reb_mark);

			/* the pass is over: the next populate call starts one */
			conf->reb_next = U64_MAX;
#ifdef RAIDKM_MD_INTR_REPAIR_SETS_OFFSET
			/* interrupted on an array with no resync pending: the
			 * population changed no parity, so the array stays
			 * clean (see the end of this block) */
			pop_intr_clean =
				test_bit(MD_RECOVERY_INTR, &mddev->recovery) &&
				mddev->recovery_cp == MaxSector;
#endif
			/* A pass that ENDED CLEANLY hit no unreconstructable
			 * address — that INTRs it, via md_done_sync(ok=0), which
			 * lands before this call even from the final drain — so
			 * any pause is from an earlier pass: lift it and let
			 * raid5d retry.  This is also what makes a repair count
			 * when its loop never ran (resync_min at the device end). */
			if (!test_bit(MD_RECOVERY_INTR, &mddev->recovery)) {
				WRITE_ONCE(conf->reb_pop_stuck, false);
				WRITE_ONCE(conf->reb_fail_sector, U64_MAX);
			}

			if (!test_bit(MD_RECOVERY_INTR, &mddev->recovery) &&
			    mark >= mddev->dev_sectors) {
				struct rkdcl_reb *r = &conf->reb[cpop];

				r->state = RKDCL_ASSIGN_POPULATED;
				conf->reb_pop = -1;
				pr_info("md/raid:%s: declustered: population of disk %d into spare col %d COMPLETE — redundancy restored (%d assignment(s) active)\n",
					mdname(mddev), r->disk, r->spare,
					conf->nreb);
			}
			raidkm_dcl_journal_write(conf, false);
		}

		/* RHEL 10.2 port fix #9: the builtin md core's bitmap_ops sync
		 * helpers (bitmap_start_sync / cond_end_sync / end_sync /
		 * close_sync) dereference mddev->bitmap *without* a NULL guard
		 * (verified by disassembling the running bitmap_start_sync:
		 * it loads mddev->bitmap and calls _raw_spin_lock_irq on it
		 * with no NULL check).  A raidkm array created with
		 * --bitmap=none has mddev->bitmap == NULL, so any of these
		 * calls panics.  Stock raid5/6 reaches them only with a bitmap
		 * present; gate them on the bitmap actually existing. */
		if (mddev->curr_resync < max_sector) { /* aborted */
			if (mddev->bitmap)
				mddev->bitmap_ops->end_sync(mddev,
						mddev->curr_resync, &sync_blocks);
		} else { /* completed sync */
			conf->fullsync = 0;
			/* a whole resync re-derived every CRC in its scope
			 * -- unless it skipped the array (too degraded) */
			if (test_bit(MD_RECOVERY_SYNC, &mddev->recovery) &&
			    !test_bit(MD_RECOVERY_REQUESTED, &mddev->recovery) &&
			    !conf->csum_sync_skipped)
				conf->csum_fullsync = conf->csum_nobitmap =
					false;
		}
		conf->csum_sync_skipped = false;
		if (mddev->bitmap)
			mddev->bitmap_ops->close_sync(mddev);

#ifdef RAIDKM_MD_INTR_REPAIR_SETS_OFFSET
		/*
		 * md_finish_sync(), called right after this, records an
		 * interrupted repair's position as resync_offset even on a
		 * clean array (older md core kept MaxSector there).  A
		 * declustered population rides a repair pass but writes only
		 * spare columns from decoded data, so a clean array is still
		 * clean when it stops: report the pass as reaching the end so
		 * md records MaxSector.  Otherwise a stop or reboot during the
		 * population leaves a degraded array "dirty" and the next
		 * assemble refuses it (cannot start dirty degraded array).
		 * Relies on md_do_sync()'s tail as of Ubuntu 7.0.0-43: this
		 * call, then md_finish_sync() (nothing in between touches
		 * curr_resync or resync_offset), then curr_resync reset to
		 * MD_RESYNC_NONE.  raidkm-test-declustered-populate.sh (stop
		 * mid-population, degraded re-assemble) fails if md changes it.
		 */
		if (pop_intr_clean)
			mddev->curr_resync = MaxSector;
#endif
		return 0;
	}

	/* Allow raid5_quiesce to complete */
	wait_event(conf->wait_for_reshape, conf->quiesce != 2);

	if (test_bit(MD_RECOVERY_RESHAPE, &mddev->recovery))
		return reshape_request(mddev, sector_nr, skipped);

	/* Declustered Phase 4: a copy-from-spare rebalance rides md's RECOVER
	 * for the added replacement — intercept ONLY a genuine RECOVER pass.
	 * A dirty-assemble RESYNC or a user check/repair while COPYING must
	 * fall through to the normal machinery (which runs with degraded
	 * semantics for R's !In_sync slots): hijacking them would silently
	 * skip the parity work they exist to do AND mis-drive the copy from
	 * a pass whose reap never activates R. */
	if (conf->dcl && conf->reb_pop >= 0 &&
	    conf->reb[conf->reb_pop].state == RKDCL_ASSIGN_COPYING &&
	    test_bit(MD_RECOVERY_RECOVER, &mddev->recovery) &&
	    !test_bit(MD_RECOVERY_REQUESTED, &mddev->recovery) &&
	    !test_bit(MD_RECOVERY_SYNC, &mddev->recovery))
		return raidkm_dcl_copy_request(mddev, sector_nr, skipped);

	/* §13 guard: a STOCK recover must never run while assignments are
	 * live unless it is the armed copy above.  Reachable when an
	 * ASSEMBLE carries a recovering replacement whose COPYING arm
	 * journal a crash beat (mdadm's --add wrote R's slot-assigning SB
	 * before the arm; the hot-add shapes are handled in
	 * raid5_add_disk): under a redirect, stock rebuild writes to an
	 * ASSIGNED slot land on the spare (R would be blessed In_sync
	 * without ever being written), and hosted spare content on an
	 * unassigned recovering slot is never rebuilt.  Retire everything
	 * (the all-or-nothing rule — every slot then decodes) and let the
	 * restarted recovery run as the validated decode leg.  Journal
	 * failure: claim no progress; the next pass retries. */
	if (conf->dcl && conf->nreb &&
	    test_bit(MD_RECOVERY_RECOVER, &mddev->recovery) &&
	    !test_bit(MD_RECOVERY_REQUESTED, &mddev->recovery) &&
	    !test_bit(MD_RECOVERY_SYNC, &mddev->recovery)) {
		raidkm_dcl_retire_all(mddev,
				      "unarmed recovery under live assignments");
		set_bit(MD_RECOVERY_INTR, &mddev->recovery);
		*skipped = 1;
		return 0;
	}

	/* Declustered Phase 3: while a population is ARMED, any requested
	 * sync IS the population pass (a plain check/repair scrub would be
	 * meaningless mid-population; it comes back once POPULATED).
	 * POPULATING only — reb_pop also indexes a COPYING entry for whole
	 * copy sessions, and a user check/repair must then fall through to
	 * the normal (redirect-aware) machinery, NOT drive a population
	 * pass that advances the copy's mark without writing R. */
	if (conf->dcl && conf->reb_pop >= 0 &&
	    conf->reb[conf->reb_pop].state == RKDCL_ASSIGN_POPULATING &&
	    test_bit(MD_RECOVERY_REQUESTED, &mddev->recovery))
		return raidkm_dcl_populate_request(mddev, sector_nr, skipped);

	/* No need to check resync_max as we never do more than one
	 * stripe, and as resync_max will always be on a chunk boundary,
	 * if the check in md_do_sync didn't fire, there is no chance
	 * of overstepping resync_max here
	 */

	/* if there is too many failed drives and we are trying
	 * to resync, then assert that we are finished, because there is
	 * nothing we can do.
	 */
	/* row map: rows that hold no data (and, for check, rows not yet
	 * synced) need no pass */
	if (conf->rowmap) {
		sector_t rv = raidkm_rowmap_sync_skip(mddev, sector_nr,
						      max_sector);

		if (rv) {
			raidkm_rowmap_bitmap_skipped(mddev, sector_nr, rv);
			*skipped = 1;
			return rv;
		}
	}
	if (mddev->degraded >= conf->max_degraded &&
	    test_bit(MD_RECOVERY_SYNC, &mddev->recovery)) {
		sector_t rv = mddev->dev_sectors - sector_nr;
		/* nothing re-derived: the CRCs still lag (csum_fullsync) */
		conf->csum_sync_skipped = true;
		*skipped = 1;
		return rv;
	}
	/* RHEL 10.2 port fix #9 (cont.): only consult the bitmap when one
	 * exists.  Without a bitmap, bitmap_start_sync would conceptually
	 * "always resync", so the skip-block optimisation simply does not
	 * apply (matches the NULL-bitmap behaviour of the upstream helper). */
	if (mddev->bitmap &&
	    !test_bit(MD_RECOVERY_REQUESTED, &mddev->recovery) &&
	    !conf->fullsync && !conf->csum_nobitmap &&
	    !mddev->bitmap_ops->start_sync(mddev, sector_nr, &sync_blocks,
					   true) &&
	    sync_blocks >= RAID5_STRIPE_SECTORS(conf)) {
		/* we can skip this block, and probably more */
		do_div(sync_blocks, RAID5_STRIPE_SECTORS(conf));
		*skipped = 1;
		/* keep things rounded to whole stripes */
		return sync_blocks * RAID5_STRIPE_SECTORS(conf);
	}

	if (mddev->bitmap)
		mddev->bitmap_ops->cond_end_sync(mddev, sector_nr, false);

	/* lost list: a dirty degraded pass checks each row before it touches
	 * it, and entries kept in memory (read-only) go to disk before any
	 * pass writes.  A failure parks the pass (frozen: md would restart it
	 * at the same row for ever); sync_action=idle or resync retries it. */
	if (unlikely(conf->lost) &&
	    (READ_ONCE(conf->lost->ro_pending) || raidkm_lost_gating(conf) ||
	     (conf->stash && READ_ONCE(conf->stash->pending)) ||
	     raidkm_lost_restoring(conf)) &&
	    raidkm_lost_gate_sync(conf, sector_nr, max_sector)) {
		pr_err("md/raid:%s: lost list: cannot check or record the rows at %llu; the pass is frozen\n",
		       mdname(mddev), (unsigned long long)sector_nr);
		set_bit(MD_RECOVERY_FROZEN, &mddev->recovery);
		return 0;
	}

	/*
	 * Row rebuild: one chunk-aligned row at a time, k chunk-sized survivor
	 * reads, one decode, one chunk-sized write to the member being rebuilt,
	 * instead of 32 stripe heads of 4 KiB.  A row with I/O already in
	 * flight falls through to the stripe cache below.  Native checksum
	 * rides along: the row engine verifies the survivors and publishes the
	 * CRCs for the chunk it writes itself.
	 */
	row_target = raidkm_row_rebuild_target(mddev, sector_nr, &tslot);
	row_win = row_target ? raidkm_row_win_size(conf) : 0;
	/*
	 * Row resync and check: the same engine with no target -- each row is
	 * read from all k + m members, and its parity compared with what the
	 * data encodes to (raidkm_row_sync_chunk).  It always runs through the
	 * window: the synchronous bands are the rebuild's control arm, and
	 * rk_row_sync=0 is this one's.
	 */
	row_sync = !row_target && raidkm_row_sync_pass(mddev);
	if (row_sync)
		row_win = raidkm_row_win_size(conf) ?: RK_ROW_REBUILD_WINDOW;
	/* lost list: the row engines look ahead of the rows checked (or
	 * restored) so far */
	if (raidkm_lost_gating(conf) || raidkm_lost_restoring(conf)) {
		row_target = NULL;
		row_sync = false;
		row_win = 0;
	}
	/*
	 * A pass the look-ahead window no longer serves -- the knob turned
	 * off, a second failure, rk_row_rebuild cleared -- must not leave its
	 * workers rebuilding chunks the stripe cache is about to take whole
	 * windows of.  (A call that merely is not on the chunk grid keeps the
	 * window: that is the stripe cache finishing ONE declined chunk.)
	 */
	if (!row_win)
		raidkm_row_win_drain(conf, conf->row_rb);
	if ((row_target || row_sync) && !(sector_nr % conf->chunk_sectors) &&
	    sector_nr + conf->chunk_sectors <= max_sector) {
		unsigned long band_started;
		sector_t did;

		raidkm_row_rb_pace_wait(mddev);
		band_started = jiffies;

		if (row_win)
			did = raidkm_row_rebuild_window(mddev, sector_nr,
					raidkm_rowmap_run_end(mddev, sector_nr,
						raidkm_row_bitmap_run_end(mddev,
							sector_nr, max_sector,
							row_win)),
							row_target,
							tslot, -1,
							conf->raid_disks -
							conf->m,
							row_sync ? conf->m : 0,
							row_win);
		else
			did = raidkm_row_rebuild_band(mddev, sector_nr,
					raidkm_rowmap_run_end(mddev, sector_nr,
							      max_sector),
					row_target, tslot);

		/*
		 * The row engine has synced these chunks: tell the bitmap, as
		 * the stripe path does for every stripe it queues (below), so
		 * that the end of the pass can clear their dirty state.
		 * Without this a row rebuild left every region written while
		 * the array was degraded dirty for good -- harmless to the
		 * data, but each later resync or re-add went over them again.
		 * As there, not while a member is still missing.  One call
		 * covers the bitmap chunk @s is in and says where it ends,
		 * which may be well short of a raid chunk or far beyond it.
		 */
		if (did && mddev->bitmap) {
			bool degraded = raidkm_still_degraded(conf);
			sector_t s = sector_nr;

			while (s < sector_nr + did) {
				mddev->bitmap_ops->start_sync(mddev, s,
							      &sync_blocks,
							      degraded);
				s += max_t(sector_t, sync_blocks,
					   RAID5_STRIPE_SECTORS(conf));
			}
		}

		if (did) {
			/*
			 * Real progress, like the reshape bands: md_do_sync
			 * adds our return to recovery_active after we return
			 * and nothing else would take it back off.
			 */
			raidkm_done_sync(mddev, did, 1);
			raidkm_row_rb_pace(mddev, did, band_started);
			return did;
		}
		/*
		 * Nothing claimed at a chunk boundary: the stripe cache takes
		 * this chunk, and the window below stops at the next boundary,
		 * so md's next call is back on the chunk grid and tries a band
		 * again.  Count the chunk, so that rebuild_done +
		 * rebuild_stripe_chunks covers every chunk that reached a
		 * band.  (A pass raidkm_row_rebuild_target() turns away -- a
		 * replacement, a pass resumed below recovery_offset -- and
		 * chunks a bitmap skips are not counted.)
		 */
		atomic64_inc(row_sync ? &conf->row_sync_stripe_chunks :
					&conf->row_rebuild_stripe_chunks);
	}

	/*
	 * The stripe cache takes it from here, and the window must not be
	 * working on what it takes.  A chunk the window declined is behind the
	 * window's head by now.  But md's cursor can also arrive inside a
	 * chunk the window still holds without passing through the row branch
	 * above: a bitmap chunk smaller than the raid chunk lets a skip (at
	 * the top) end in the middle of one.  Stop the window first; the next
	 * call on the chunk grid starts it again where md is.
	 */
	if (conf->row_rb && conf->row_rb->active) {
		sector_t c = sector_nr;

		sector_div(c, conf->chunk_sectors);
		if ((s64)c >= conf->row_rb->head)
			raidkm_row_win_drain(conf, conf->row_rb);
	}

	/* First stripe: block if stripe cache is full, then throttle. */
	sh = raid5_get_active_stripe(conf, NULL, sector_nr, 0, R5_GAS_NOBLOCK);
	if (sh == NULL) {
		sh = raid5_get_active_stripe(conf, NULL, sector_nr, 0, 0);
		schedule_timeout_uninterruptible(1);
	}

	/* Check whether the array will still be degraded after recovery/resync.
	 * This must be evaluated *after* the (possibly sleeping) stripe
	 * allocation above: a drive that fails while we wait has to be reflected
	 * here, or md_bitmap could wrongly clear the NEEDED bit for a region
	 * that is in fact still degraded.
	 * Note in case of > 1 drive failures it's possible we're rebuilding
	 * one drive while leaving another faulty drive in array.
	 */
	still_degraded = raidkm_still_degraded(conf);
	if (mddev->bitmap)
		mddev->bitmap_ops->start_sync(mddev, sector_nr, &sync_blocks,
					      still_degraded);
	set_bit(STRIPE_SYNC_REQUESTED, &sh->state);
	set_bit(STRIPE_HANDLE, &sh->state);
	raid5_release_stripe(sh);

	/* Declustered: every group of this row shares the device sector, so
	 * one sync address means ngroups stripes.  md_do_sync credits
	 * recovery_active only with our RETURN value (one stripe's worth —
	 * the address must advance by one row), but EVERY group stripe calls
	 * md_done_sync() on completion; credit the extras here so the counter
	 * balances instead of going negative and wedging md_do_sync's drain
	 * wait (same manual accounting the COW reshape uses). */
	if (conf->dcl) {
		int grp;

		for (grp = 1; grp < (int)conf->dcl->ngroups; grp++) {
			raidkm_recovery_active_add(mddev,
						   RAID5_STRIPE_SECTORS(conf));
			sh = raid5_get_active_stripe(conf, NULL, sector_nr,
						     grp, 0);
			set_bit(STRIPE_SYNC_REQUESTED, &sh->state);
			set_bit(STRIPE_HANDLE, &sh->state);
			raid5_release_stripe(sh);
		}
	}

	/* Submit remaining stripes in the window non-blocking.  Stop early
	 * if the stripe cache is full — the disk queue is already saturated.
	 *
	 * While the row rebuild can take this pass (row_target), the window
	 * ends at the next chunk boundary.  The row path is only tried with md's cursor on
	 * a boundary, and our return value is what moves the cursor: a window
	 * cut short by competing I/O (below) returns an arbitrary number of
	 * stripes, and without this bound the cursor then steps over every
	 * later boundary, so the rest of the pass went through the stripe
	 * cache with no counter moving (8+2 QLC over NVMe-oF, rebuilding under
	 * a 37 GB/s degraded read: 128 KiB spare writes until the first
	 * declined row, then 6-12 KiB for the rest of the pass, with
	 * rebuild_stripe_chunks at 1).
	 */
	win_end = max_sector;
	if (row_target || row_sync) {
		sector_t next = sector_nr - (sector_nr % conf->chunk_sectors) +
				conf->chunk_sectors;

		win_end = min(win_end, next);
	}
	/* ... and it stops where the row map says the pass skips again */
	win_end = raidkm_rowmap_run_end(mddev, sector_nr, win_end);
	win_sector = sector_nr + RAID5_STRIPE_SECTORS(conf);
	for (submitted = 1;
	     !conf->dcl &&	/* declustered: groups above replace the window */
	     submitted < RAID5_SYNC_WINDOW && win_sector < win_end;
	     submitted++, win_sector += RAID5_STRIPE_SECTORS(conf)) {
		if (waitqueue_active(&conf->wait_for_stripe))
			break;
		/* Reserve cache for user I/O only when it is actually competing.
		 * preread_active_stripes is nonzero whenever stripes are queued
		 * for I/O (reads, and the read phase of RMW writes).  When it is
		 * zero (rebuild only, Phase 2) the window fills to the normal
		 * 75% limit with no penalty. */
		if (atomic_read(&conf->preread_active_stripes) > 0 &&
		    atomic_read(&conf->active_stripes) >=
		    conf->max_nr_stripes / RAID5_SYNC_HWMARK)
			break;
		sh = raid5_get_active_stripe(conf, NULL, win_sector, 0,
					     R5_GAS_NOBLOCK);
		if (!sh)
			break;
		/*
		 * Honor the bitmap: only queue stripes whose region actually
		 * needs syncing.  start_sync() returns false for an already
		 * in-sync region and, for a clean counter, makes no state
		 * change -- so stop extending the window at the dirty/clean
		 * boundary instead of forcing a needless resync of clean
		 * stripes.  (Without a bitmap every region is synced, as before;
		 * the next sync_request call skips a clean run via the bitmap
		 * check at the top of this function.)
		 */
		if (mddev->bitmap &&
		    !mddev->bitmap_ops->start_sync(mddev, win_sector,
						   &sync_blocks, still_degraded)) {
			raid5_release_stripe(sh);
			break;
		}
		set_bit(STRIPE_SYNC_REQUESTED, &sh->state);
		set_bit(STRIPE_HANDLE, &sh->state);
		raid5_release_stripe(sh);
	}

	return submitted * RAID5_STRIPE_SECTORS(conf);
}

static int  retry_aligned_read(struct r5conf *conf, struct bio *raid_bio,
			       unsigned int offset)
{
	/* We may not be able to submit a whole bio at once as there
	 * may not be enough stripe_heads available.
	 * We cannot pre-allocate enough stripe_heads as we may need
	 * more than exist in the cache (if we allow ever large chunks).
	 * So we do one stripe head at a time and record in
	 * ->bi_hw_segments how many have been done.
	 *
	 * We *know* that this entire raid_bio is in one chunk, so
	 * it will be only one 'dd_idx' and only need one call to raid5_compute_sector.
	 */
	struct stripe_head *sh;
	int dd_idx;
	sector_t sector, logical_sector, last_sector;
	int scnt = 0;
	int handled = 0;
	int previous = 0;

	logical_sector = raid_bio->bi_iter.bi_sector &
		~((sector_t)RAID5_STRIPE_SECTORS(conf)-1);
	/*
	 * The bypass gate only admits aligned reads while no reshape runs,
	 * but a failed one can be QUEUED for this stripe-cache retry just as
	 * a reshape arms and replayed after it — start_reshape's quiesce
	 * pulse even waits for exactly these (active_aligned_reads).  Build
	 * the retry stripe under the geometry of the bio's reshape region,
	 * like make_stripe_request: an un-migrated chunk needs the PREVIOUS
	 * geometry — during a dcl g-change the stripe dimensions differ, so
	 * previous==0 would pair an old-map sector with new-geometry
	 * dimensions and read the wrong cells.  (The bio spans one chunk and
	 * the dcl frontier advances in whole rows, so one location decision
	 * covers the whole bio.)
	 *
	 * A chunk INSIDE the claimed band cannot be served at all until the
	 * band commits — and we cannot park either: this bio HOLDS
	 * active_aligned_reads, which the band's own quiesce pulse waits on,
	 * so requeueing here would deadlock the reshape against ourselves.
	 * Fail the bio instead (it already failed once to get here; never
	 * wrong data, never a wait on a window this path cannot outlive).
	 */
	if (unlikely(conf->reshape_progress != MaxSector)) {
		enum reshape_loc loc = get_reshape_loc(conf->mddev, conf,
						       logical_sector);

		if (loc == LOC_INSIDE_RESHAPE) {
			raid_bio->bi_status = BLK_STS_IOERR;
			bio_endio(raid_bio);
			if (atomic_dec_and_test(&conf->active_aligned_reads))
				wake_up(&conf->wait_for_quiescent);
			return handled;
		}
		previous = (loc == LOC_AHEAD_OF_RESHAPE);
	}
	sector = raid5_compute_sector(conf, logical_sector,
				      previous, &dd_idx, NULL);
	last_sector = bio_end_sector(raid_bio);

	for (; logical_sector < last_sector;
	     logical_sector += RAID5_STRIPE_SECTORS(conf),
		     sector += RAID5_STRIPE_SECTORS(conf),
		     scnt++) {

		if (scnt < offset)
			/* already done this stripe */
			continue;

		sh = raid5_get_active_stripe(conf, NULL, sector,
				raidkm_dcl_group_of(conf, logical_sector,
						    previous),
				R5_GAS_NOBLOCK | R5_GAS_NOQUIESCE |
				(previous ? R5_GAS_PREVIOUS : 0));
		if (!sh) {
			/* failed to get a stripe - must wait */
			conf->retry_read_aligned = raid_bio;
			conf->retry_read_offset = scnt;
			return handled;
		}

		if (unlikely(previous) &&
		    stripe_ahead_of_reshape(conf->mddev, conf, sh)) {
			/* The frontier is crossing this bio's stripe right
			 * now (some cells already migrated).  Same rule as
			 * the INSIDE case above: we cannot park while holding
			 * active_aligned_reads, and a straddling previous
			 * stripe must not serve reconstruct paths — fail the
			 * once-failed bio rather than wait or read wrong. */
			raid5_release_stripe(sh);
			raid_bio->bi_status = BLK_STS_IOERR;
			bio_endio(raid_bio);
			if (atomic_dec_and_test(&conf->active_aligned_reads))
				wake_up(&conf->wait_for_quiescent);
			return handled;
		}

		if (!add_stripe_bio(sh, raid_bio, dd_idx, 0, previous)) {
			int hash;

			/* Upstream 7f9f7c697474 ("md/raid5: fix soft lockup in
			 * retry_aligned_read"): release via temp_inactive_list, not
			 * the released_stripes llist, so raid5d can break out of its
			 * loop and handle_stripe() gets to resolve the overlap. */
			spin_lock_irq(&conf->device_lock);
			hash = sh->hash_lock_index;
			__release_stripe(conf, sh, &conf->temp_inactive_list[hash]);
			spin_unlock_irq(&conf->device_lock);
			conf->retry_read_aligned = raid_bio;
			conf->retry_read_offset = scnt;
			return handled;
		}

		set_bit(R5_ReadNoMerge, &sh->dev[dd_idx].flags);
		handle_stripe(sh);
		raid5_release_stripe(sh);
		handled++;
	}

	bio_endio(raid_bio);

	if (atomic_dec_and_test(&conf->active_aligned_reads))
		wake_up(&conf->wait_for_quiescent);
	return handled;
}

static int handle_active_stripes(struct r5conf *conf, int group,
				 struct r5worker *worker,
				 struct list_head *temp_inactive_list)
		__must_hold(&conf->device_lock)
{
	struct stripe_head *batch[MAX_STRIPE_BATCH], *sh;
	int i, batch_size = 0, hash;
	bool release_inactive = false, flush;

	while (batch_size < MAX_STRIPE_BATCH &&
			(sh = __get_priority_stripe(conf, group)) != NULL)
		batch[batch_size++] = sh;

	if (batch_size == 0) {
		for (i = 0; i < NR_STRIPE_HASH_LOCKS; i++)
			if (!list_empty(temp_inactive_list + i))
				break;
		if (i == NR_STRIPE_HASH_LOCKS) {
			spin_unlock_irq(&conf->device_lock);
			log_flush_stripe_to_raid(conf);
			spin_lock_irq(&conf->device_lock);
			return batch_size;
		}
		release_inactive = true;
	}
	spin_unlock_irq(&conf->device_lock);

	release_inactive_stripe_list(conf, temp_inactive_list,
				     NR_STRIPE_HASH_LOCKS);

	r5l_flush_stripe_to_raid(conf->log);
	if (release_inactive) {
		spin_lock_irq(&conf->device_lock);
		return 0;
	}

	/* (sampled before handle_stripe: a finished sync clears the bit) */
	flush = READ_ONCE(conf->batch_flush) && current->plug;
	for (i = 0; i < batch_size && flush; i++)
		if (test_bit(STRIPE_SYNCING, &batch[i]->state) ||
		    test_bit(STRIPE_SYNC_REQUESTED, &batch[i]->state) ||
		    test_bit(STRIPE_EXPANDING, &batch[i]->state) ||
		    test_bit(STRIPE_EXPAND_SOURCE, &batch[i]->state))
			flush = false;
	for (i = 0; i < batch_size; i++)
		handle_stripe(batch[i]);
	log_write_stripe_run(conf);
	/*
	 * rk_batch_flush: the worker's plug holds every member bio it has
	 * built until the plug ends -- after the worker's last batch, often
	 * many batches later.  Send this batch's now.  The block layer still
	 * merges within the batch; on rotational members, where the longer
	 * plug merges more, the default leaves it off.  Not for a batch with
	 * resync/recovery or reshape stripes: that stream is sequential, nobody waits on
	 * a single stripe of it, and its member requests grow by merging
	 * across batches (below a large-IU SSD's unit, a rebuild costs whole
	 * unit rewrites).  Bios that rk_bio_sort defers are not in the plug
	 * yet: they go when the worker finishes (flush_deferred_bios), as
	 * without this.
	 * __blk_flush_plug is not exported: end the plug and start it again.
	 * The callers (raid5d, raid5_do_work) run this under their own stack
	 * plug and nothing outside them does, so current->plug is theirs;
	 * flushed, it is empty, and starting it again is a fresh plug.
	 */
	if (flush) {
		struct blk_plug *plug = current->plug;

		blk_finish_plug(plug);
		blk_start_plug(plug);
	}

	cond_resched();

	spin_lock_irq(&conf->device_lock);
	for (i = 0; i < batch_size; i++) {
		hash = batch[i]->hash_lock_index;
		__release_stripe(conf, batch[i], &temp_inactive_list[hash]);
	}
	return batch_size;
}

#ifdef RAIDKM_FAULT_INJECT
/* testing only: hold each worker before it looks at its group, so work
 * queued before a worker-group swap is still running across it
 * (raidkm-test-gtc-swap.sh G3).  Fault-inject builds only: no sleep in the
 * stripe-worker path of a production module. */
static unsigned int gtc_test_work_delay_ms;
module_param(gtc_test_work_delay_ms, uint, 0644);
MODULE_PARM_DESC(gtc_test_work_delay_ms,
		 "TESTING ONLY: delay each stripe worker this many ms before it handles stripes");
#endif

static void raid5_do_work(struct work_struct *work)
{
	struct r5worker *worker = container_of(work, struct r5worker, work);
	struct r5worker_group *group = worker->group;
	struct r5conf *conf = group->conf;
	struct mddev *mddev = conf->mddev;
	int group_id;
	int handled;
	struct blk_plug plug;

	pr_debug("+++ raid5worker active\n");

#ifdef RAIDKM_FAULT_INJECT
	{
		unsigned int delay_ms = READ_ONCE(gtc_test_work_delay_ms);

		if (unlikely(delay_ms))
			msleep(delay_ms);
	}
#endif
	blk_start_plug(&plug);
	handled = 0;
	spin_lock_irq(&conf->device_lock);
	/* a worker of groups that were swapped out (raidkm_swap_worker_groups
	 * flushes before the swap, so this is a backstop): it took its index
	 * as group - conf->worker_groups, against the new array -- wild
	 * (a field-reported crash).  The index is the group's own, checked against the
	 * array now published. */
	group_id = group->index;
	if (WARN_ON_ONCE(group_id < 0 || group_id >= conf->group_cnt ||
			 conf->worker_groups + group_id != group)) {
		worker->working = false;
		spin_unlock_irq(&conf->device_lock);
		blk_finish_plug(&plug);
		return;
	}
	while (1) {
		int batch_size, released;

		released = release_stripe_list(conf, worker->temp_inactive_list);

		batch_size = handle_active_stripes(conf, group_id, worker,
						   worker->temp_inactive_list);
		worker->working = false;
		if (!batch_size && !released)
			break;
		handled += batch_size;
		wait_event_lock_irq(mddev->sb_wait,
			!test_bit(MD_SB_CHANGE_PENDING, &mddev->sb_flags),
			conf->device_lock);
	}
	pr_debug("%d stripes handled\n", handled);

	spin_unlock_irq(&conf->device_lock);

	flush_deferred_bios(conf);

	r5l_flush_stripe_to_raid(conf->log);

	async_tx_issue_pending_all();
	blk_finish_plug(&plug);

	pr_debug("--- raid5worker inactive\n");
}

/*
 * This is our raid5 kernel thread.
 *
 * We scan the hash table for stripes which can be handled now.
 * During the scan, completed stripes are saved for us by the interrupt
 * handler, so that they will not have to wait for our next wakeup.
 */
static int raidkm_dcl_arm(struct mddev *mddev, unsigned int x);

/* Stock recovery has a device to rebuild onto: a usable member that is
 * not In_sync -- an unslotted spare, a slotted member mid-recovery, or a
 * hot-replace target.  Caller holds mddev lock (rdev list). */
static bool raidkm_dcl_recovery_target(struct mddev *mddev)
{
	struct md_rdev *rdev;

	rdev_for_each(rdev, mddev)
		if (!test_bit(Faulty, &rdev->flags) &&
		    !test_bit(Journal, &rdev->flags) &&
		    !test_bit(In_sync, &rdev->flags))
			return true;
	return false;
}

static void raid5d(struct md_thread *thread)
{
	struct mddev *mddev = thread->mddev;
	struct r5conf *conf = mddev->private;
	int handled;
	bool rm_ok;
	struct blk_plug plug;

	pr_debug("+++ raid5d active\n");

	/* Declustered population armed but nothing running: (re-)request the
	 * sync.  One-shot triggers (run()-time resume, sysfs arming) can be
	 * eaten by md_check_recovery's readonly/reap handling during
	 * assemble (observed: the resume bits vanished and a no-op RECOVER
	 * ran instead) — this idempotent re-arm makes the population pass
	 * inevitable while the assignment stays POPULATING. */
	if (conf->dcl && conf->reb_pop >= 0 &&
	    conf->reb[conf->reb_pop].state == RKDCL_ASSIGN_POPULATING &&
	    md_is_rdwr(mddev) && !READ_ONCE(conf->reb_pop_stuck) &&
	    !test_bit(MD_RECOVERY_RUNNING, &mddev->recovery) &&
	    !test_bit(MD_RECOVERY_NEEDED, &mddev->recovery)) {
		set_bit(MD_RECOVERY_REQUESTED, &mddev->recovery);
		set_bit(MD_RECOVERY_SYNC, &mddev->recovery);
		set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
	}
	/* A COPYING assignment rides md's own RECOVER for the recovering
	 * replacement — nudge md_check_recovery to (re)start it; the
	 * copy_request branch intercepts the RECOVER sync addresses.  When
	 * no RECOVER can ever service it (replacement absent/Faulty) or the
	 * copy is done but its retire journal needs a retry, queue the
	 * rescue worker instead: raid5d must never quiesce itself, and a
	 * bare re-nudge would spin forever. */
	if (conf->dcl && conf->reb_pop >= 0 &&
	    conf->reb[conf->reb_pop].state == RKDCL_ASSIGN_COPYING &&
	    md_is_rdwr(mddev)) {
		int cX = conf->reb[conf->reb_pop].disk;
		struct md_rdev *crdev = conf->disks[cX].rdev;

		if (!crdev || test_bit(Faulty, &crdev->flags) ||
		    (u64)atomic64_read(&conf->reb_mark) >= mddev->dev_sectors)
			queue_work(system_unbound_wq, &conf->dcl_rescue_work);
		else if (!test_bit(MD_RECOVERY_RUNNING, &mddev->recovery) &&
			 !test_bit(MD_RECOVERY_NEEDED, &mddev->recovery))
			set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
	}

	/* Declustered auto-arm RESCAN: the error-handler park (reb_want) is
	 * a one-shot single slot, so on its own it drops (a) the second of
	 * two burst failures (want occupied for the whole pre-arm window,
	 * which spans entire recoveries/populations) and (b) disks left
	 * missing after retire-all — raid5_error never re-fires for an
	 * already-Faulty member.  Re-derive the want from the array state
	 * instead of trusting the one-shot handoff: any missing/Faulty
	 * member not covered by an active assignment gets parked.  Same
	 * lock as the error handler's park (device_lock). */
	if (conf->dcl && conf->dcl_auto && md_is_rdwr(mddev) &&
	    READ_ONCE(conf->reb_want) < 0 && conf->reb_pop < 0 &&
	    conf->nreb < (int)conf->dcl->s &&
	    !test_bit(MD_BROKEN, &mddev->flags)) {
		int di, ai;

		spin_lock_irq(&conf->device_lock);
		for (di = 0; di < conf->raid_disks && conf->reb_want < 0;
		     di++) {
			struct md_rdev *rdev = conf->disks[di].rdev;
			struct md_rdev *rep = conf->disks[di].replacement;

			if (rdev && !test_bit(Faulty, &rdev->flags))
				continue;	/* member alive */
			/* a completed hot replace leaves the old rdev Faulty
			 * here until remove_and_add_spares swaps the In_sync
			 * replacement in: the slot is healthy, not missing */
			if (rep && !test_bit(Faulty, &rep->flags))
				continue;
			for (ai = 0; ai < conf->nreb; ai++)
				if (conf->reb[ai].disk == di)
					break;
			if (ai == conf->nreb)
				conf->reb_want = di;
		}
		spin_unlock_irq(&conf->device_lock);
	}

	/* Declustered auto-arm service: a failed slot was parked in
	 * reb_want (by the error handler or the rescan above; neither can
	 * journal from its context).  Arm it here through the same path as
	 * the sysfs store.  trylock only — raid5d must never sleep on
	 * mddev_lock (md_check_recovery precedent); a failed trylock, a
	 * running recovery, or a running population (arm returns -EBUSY)
	 * retries on the next pass — a second failure's population starts
	 * when the first completes. */
	if (conf->dcl && READ_ONCE(conf->reb_want) >= 0 &&
	    md_is_rdwr(mddev) && mddev_trylock(mddev)) {
		int x = conf->reb_want;

		if (conf->nreb >= (int)conf->dcl->s) {
			conf->reb_want = -1;	/* table full */
		} else if (raidkm_dcl_recovery_target(mddev)) {
			/* md's stock recovery has a device to rebuild onto (a
			 * spare, or a member already slotted and recovering).
			 * Arming now livelocks: the §13 guard in
			 * raid5_sync_request retires every live assignment
			 * when that recovery (re)starts and interrupts it, and
			 * the rescan re-arms the next uncovered slot (found by
			 * the chaos harness: dcl m=3 at degraded 3 with spares,
			 * ~8 arm/retire/interrupt cycles a second, recovery
			 * never finishing).  Drop the want; the rescan re-parks
			 * it once every usable member is In_sync. */
			conf->reb_want = -1;
		} else if (conf->reb_pop < 0 &&
			   !test_bit(MD_RECOVERY_RUNNING, &mddev->recovery)) {
			int err = raidkm_dcl_arm(mddev, x);

			if (err && err != -EBUSY)
				pr_warn("md/raid:%s: declustered: auto-arm of disk %d failed: %d\n",
					mdname(mddev), x, err);
			if (err != -EBUSY)
				conf->reb_want = -1;
		}
		mddev_unlock(mddev);
	}

	rk_ro_ack_pending(mddev);
	md_check_recovery(mddev);

	blk_start_plug(&plug);
	handled = 0;
	spin_lock_irq(&conf->device_lock);
	while (1) {
		struct bio *bio;
		int batch_size, released;
		unsigned int offset;

		if (test_bit(MD_SB_CHANGE_PENDING, &mddev->sb_flags))
			break;

		released = release_stripe_list(conf, conf->temp_inactive_list);
		if (released)
			clear_bit(R5_DID_ALLOC, &conf->cache_state);

		if (
		    !list_empty(&conf->bitmap_list)) {
			/* Now is a good time to flush some bitmap updates */
			conf->seq_flush++;
			/* pairs with raidkm_rowmap_note_write(): a stripe that
			 * read the old seq_flush had dirtied its page first */
			smp_mb();
			spin_unlock_irq(&conf->device_lock);
			/* the row map parks stripes here with no bitmap too */
			if (mddev->bitmap)
				mddev->bitmap_ops->unplug(mddev, true);
			/* a map page that reached no member keeps every parked
			 * stripe parked: the next round tries again (each
			 * failed member is md_error()ed, so it ends) */
			rm_ok = raidkm_rowmap_flush(conf);
			spin_lock_irq(&conf->device_lock);
			if (rm_ok) {
				conf->seq_write = conf->seq_flush;
				activate_bit_delay(conf,
						   conf->temp_inactive_list);
			}
		}
		raid5_activate_delayed(conf);

		while ((bio = remove_bio_from_retry(conf, &offset))) {
			int ok;
			spin_unlock_irq(&conf->device_lock);
			ok = retry_aligned_read(conf, bio, offset);
			spin_lock_irq(&conf->device_lock);
			if (!ok)
				break;
			handled++;
		}

		batch_size = handle_active_stripes(conf, ANY_GROUP, NULL,
						   conf->temp_inactive_list);
		if (!batch_size && !released)
			break;
		handled += batch_size;

		if (mddev->sb_flags & ~(1 << MD_SB_CHANGE_PENDING)) {
			spin_unlock_irq(&conf->device_lock);
			md_check_recovery(mddev);
			spin_lock_irq(&conf->device_lock);
		}
	}
	pr_debug("%d stripes handled\n", handled);

	spin_unlock_irq(&conf->device_lock);
	if (test_and_clear_bit(R5_ALLOC_MORE, &conf->cache_state) &&
	    mutex_trylock(&conf->cache_size_mutex)) {
		grow_one_stripe(conf, __GFP_NOWARN);
		/* Set flag even if allocation failed.  This helps
		 * slow down allocation requests when mem is short
		 */
		set_bit(R5_DID_ALLOC, &conf->cache_state);
		mutex_unlock(&conf->cache_size_mutex);
	}

	flush_deferred_bios(conf);

	r5l_flush_stripe_to_raid(conf->log);

	async_tx_issue_pending_all();
	blk_finish_plug(&plug);

	pr_debug("--- raid5d inactive\n");
}

static ssize_t
raid5_show_stripe_cache_size(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;
	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", conf->min_nr_stripes);
	spin_unlock(&mddev->lock);
	return ret;
}

int
raid_km_set_cache_size(struct mddev *mddev, int size)
{
	int result = 0;
	struct r5conf *conf = mddev->private;

	if (size <= 16 || size > RAID5_MAX_NR_STRIPES)
		return -EINVAL;

	WRITE_ONCE(conf->min_nr_stripes, size);
	mutex_lock(&conf->cache_size_mutex);
	while (size < conf->max_nr_stripes &&
	       drop_one_stripe(conf))
		;
	mutex_unlock(&conf->cache_size_mutex);

	md_allow_write(mddev);

	mutex_lock(&conf->cache_size_mutex);
	while (size > conf->max_nr_stripes)
		if (!grow_one_stripe(conf, GFP_KERNEL)) {
			WRITE_ONCE(conf->min_nr_stripes, conf->max_nr_stripes);
			result = -ENOMEM;
			break;
		}
	mutex_unlock(&conf->cache_size_mutex);

	return result;
}
EXPORT_SYMBOL(raid_km_set_cache_size);

static ssize_t
raid5_store_stripe_cache_size(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	if (kstrtoul(page, 10, &new))
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		err = raid_km_set_cache_size(mddev, new);
	mddev_unlock(mddev);

	return err ?: len;
}

static struct md_sysfs_entry
raid5_stripecache_size = __ATTR(stripe_cache_size, S_IRUGO | S_IWUSR,
				raid5_show_stripe_cache_size,
				raid5_store_stripe_cache_size);

static ssize_t
raid5_show_rmw_level(struct mddev  *mddev, char *page)
{
	struct r5conf *conf = mddev->private;
	if (conf)
		return sprintf(page, "%d\n", conf->rmw_level);
	else
		return 0;
}

static ssize_t
raid5_store_rmw_level(struct mddev  *mddev, const char *page, size_t len)
{
	struct r5conf *conf = mddev->private;
	unsigned long new;

	if (!conf)
		return -ENODEV;

	if (len >= PAGE_SIZE)
		return -EINVAL;

	if (kstrtoul(page, 10, &new))
		return -EINVAL;

	if (new != PARITY_DISABLE_RMW && !raid6_call.xor_syndrome)
		return -EINVAL;

	if (new != PARITY_DISABLE_RMW &&
	    new != PARITY_ENABLE_RMW &&
	    new != PARITY_PREFER_RMW)
		return -EINVAL;

	conf->rmw_level = new;
	return len;
}

static struct md_sysfs_entry
raid5_rmw_level = __ATTR(rmw_level, S_IRUGO | S_IWUSR,
			 raid5_show_rmw_level,
			 raid5_store_rmw_level);

/*
 * The tunings whose store suspends the array (stripe_size, skip_copy,
 * group_thread_cnt, worker_thread_cnt) answer a write of the value they
 * already have before the suspend.  Tuning tools rewrite every value on every
 * md change uevent (mdadm --readwrite, a writer closing the device), and each
 * suspend would drain the array's I/O for nothing.  consistency_policy still
 * suspends first: like stock raid5, it refuses a write of the current policy
 * (-EINVAL) only after the suspend, so a tool that rewrites it pays one.
 * Read as the show functions read it; the store compares again under the
 * reconfig mutex, so a change racing with this one still lands.
 */
enum raid5_tunable {
	R5T_STRIPE_SIZE,
	R5T_SKIP_COPY,
	R5T_WORKER_CNT_PER_GROUP,
};

static bool raid5_tunable_is(struct mddev *mddev, enum raid5_tunable t,
			     unsigned long val)
{
	struct r5conf *conf;
	bool same = false;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf) {
		switch (t) {
		case R5T_STRIPE_SIZE:
			same = val == RAID5_STRIPE_SIZE(conf);
			break;
		case R5T_SKIP_COPY:
			same = val == conf->skip_copy;
			break;
		case R5T_WORKER_CNT_PER_GROUP:
			same = val == conf->worker_cnt_per_group;
			break;
		}
	}
	spin_unlock(&mddev->lock);
	return same;
}

static ssize_t
raid5_show_stripe_size(struct mddev  *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%lu\n", RAID5_STRIPE_SIZE(conf));
	spin_unlock(&mddev->lock);
	return ret;
}

#if PAGE_SIZE != DEFAULT_STRIPE_SIZE
static ssize_t
raid5_store_stripe_size(struct mddev  *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;
	int size;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	if (kstrtoul(page, 10, &new))
		return -EINVAL;

	/*
	 * The value should not be bigger than PAGE_SIZE. It requires to
	 * be multiple of DEFAULT_STRIPE_SIZE and the value should be power
	 * of two.
	 */
	if (new % DEFAULT_STRIPE_SIZE != 0 ||
			new > PAGE_SIZE || new == 0 ||
			new != roundup_pow_of_two(new))
		return -EINVAL;
	if (raid5_tunable_is(mddev, R5T_STRIPE_SIZE, new))
		return len;

	err = mddev_suspend_and_lock(mddev);
	if (err)
		return err;

	conf = mddev->private;
	if (!conf) {
		err = -ENODEV;
		goto out_unlock;
	}

	if (new == conf->stripe_size)
		goto out_unlock;

	pr_debug("md/raid: change stripe_size from %lu to %lu\n",
			conf->stripe_size, new);

	if (test_bit(MD_RECOVERY_RUNNING, &mddev->recovery) ||
	    mddev->reshape_position != MaxSector || mddev->sysfs_active) {
		err = -EBUSY;
		goto out_unlock;
	}
	/* the stash records and solves 4 KiB stripes (raidkm_stash_init) */
	if (conf->stash) {
		err = -EINVAL;
		goto out_unlock;
	}

	mutex_lock(&conf->cache_size_mutex);
	size = conf->max_nr_stripes;

	shrink_stripes(conf);

	conf->stripe_size = new;
	conf->stripe_shift = ilog2(new) - 9;
	conf->stripe_sectors = new >> 9;
	if (grow_stripes(conf, size)) {
		pr_warn("md/raid:%s: couldn't allocate buffers\n",
				mdname(mddev));
		err = -ENOMEM;
	}
	mutex_unlock(&conf->cache_size_mutex);

out_unlock:
	mddev_unlock_and_resume(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raid5_stripe_size = __ATTR(stripe_size, 0644,
			 raid5_show_stripe_size,
			 raid5_store_stripe_size);
#else
static struct md_sysfs_entry
raid5_stripe_size = __ATTR(stripe_size, 0444,
			 raid5_show_stripe_size,
			 NULL);
#endif

static ssize_t
raid5_show_preread_threshold(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;
	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", conf->bypass_threshold);
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raid5_store_preread_threshold(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	if (kstrtoul(page, 10, &new))
		return -EINVAL;

	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else if (new > conf->min_nr_stripes)
		err = -EINVAL;
	else
		conf->bypass_threshold = new;
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raid5_preread_bypass_threshold = __ATTR(preread_bypass_threshold,
					S_IRUGO | S_IWUSR,
					raid5_show_preread_threshold,
					raid5_store_preread_threshold);

static ssize_t
raid5_show_skip_copy(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;
	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", conf->skip_copy);
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raid5_store_skip_copy(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	if (kstrtoul(page, 10, &new))
		return -EINVAL;
	new = !!new;
	if (raid5_tunable_is(mddev, R5T_SKIP_COPY, new))
		return len;

	err = mddev_suspend_and_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else if (new != conf->skip_copy) {
		struct request_queue *q = mddev->gendisk->queue;
		struct queue_limits lim = queue_limits_start_update(q);

		conf->skip_copy = new;
		if (new)
			lim.features |= BLK_FEAT_STABLE_WRITES;
		else
			lim.features &= ~BLK_FEAT_STABLE_WRITES;
		err = queue_limits_commit_update(q, &lim);
	}
	mddev_unlock_and_resume(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raid5_skip_copy = __ATTR(skip_copy, S_IRUGO | S_IWUSR,
					raid5_show_skip_copy,
					raid5_store_skip_copy);

static ssize_t
raidkm_show_dcl_populate(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	ssize_t ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf && conf->dcl) {
		u64 pf;
		int i;

		for (i = 0; i < conf->nreb && ret < (ssize_t)PAGE_SIZE - 64;
		     i++) {
			struct rkdcl_reb *r = &conf->reb[i];

			if (r->state == RKDCL_ASSIGN_POPULATING)
				ret += sprintf(page + ret,
					"populating %d -> spare %d mark %llu/%llu\n",
					r->disk, r->spare,
					(unsigned long long)atomic64_read(&conf->reb_mark),
					(unsigned long long)mddev->dev_sectors);
			else if (r->state == RKDCL_ASSIGN_COPYING)
				ret += sprintf(page + ret,
					"copying %d <- spare %d mark %llu/%llu\n",
					r->disk, r->spare,
					(unsigned long long)atomic64_read(&conf->reb_mark),
					(unsigned long long)mddev->dev_sectors);
			else
				ret += sprintf(page + ret,
					"populated %d -> spare %d\n",
					r->disk, r->spare);
		}
		/* how often population had to wait for its slowest stripe
		 * (raidkm_dcl_pop_admit) — a trailing line, so every reader
		 * matching the state prefix or "mark N/" is unaffected */
		if (conf->nreb)
			ret += sprintf(page + ret, "backpressure waits %llu\n",
				(unsigned long long)atomic64_read(&conf->reb_win_waits));
		/* rk_dcl_row_rebuild: rows the row engine wrote whole, and
		 * rows it handed back to the stripe path.  Also trailing. */
		if (conf->nreb && READ_ONCE(conf->dcl_row_rebuild))
			ret += sprintf(page + ret,
				"row rows %llu declined %llu\n",
				(unsigned long long)atomic64_read(&conf->dcl_row_pop_rows),
				(unsigned long long)atomic64_read(&conf->dcl_row_pop_declined));
		pf = READ_ONCE(conf->reb_fail_sector);
		if (conf->nreb && READ_ONCE(conf->reb_pop_stuck)) {
			if (pf != U64_MAX)
				ret += sprintf(page + ret,
					"paused: cannot reconstruct sector %llu\n",
					(unsigned long long)pf);
			else
				ret += sprintf(page + ret, "paused\n");
		}
		if (!conf->nreb)
			ret = sprintf(page, "none\n");
	}
	spin_unlock(&mddev->lock);
	return ret;
}

/*
 * Declustered Phase 3 arming (notes/declustered-population-design.md §3):
 * write the physical index of a FAILED/MISSING member to rebuild it into
 * the distributed spare columns.  Population rides a REQUESTED sync; on
 * completion the assignment flips to POPULATED and X-slot I/O is served by
 * the spare columns permanently (until a replacement disk is added, which
 * clears the assignment and rebuilds via stock recovery).
 */
static int raidkm_dcl_arm(struct mddev *mddev, unsigned int x)
{
	struct r5conf *conf = mddev->private;
	struct md_rdev *rdev;
	unsigned long flags;
	int i, j, err;

	if (!conf || !conf->dcl)
		return -ENODEV;
	if (x >= (unsigned int)mddev->raid_disks)
		return -EINVAL;
	if (conf->reb_pop >= 0 ||	/* populations are sequential */
	    test_bit(MD_RECOVERY_RUNNING, &mddev->recovery))
		return -EBUSY;
	if (conf->nreb >= (int)conf->dcl->s)
		return -ENOSPC;		/* every spare column consumed */
	for (i = 0; i < conf->nreb; i++)
		if (conf->reb[i].disk == (int)x)
			return -EEXIST;	/* already assigned */
	rdev = conf->disks[x].rdev;
	if (rdev && !test_bit(Faulty, &rdev->flags))
		return -EINVAL;	/* member is alive */
	/* ... or served by its replacement: after a completed hot replace
	 * the old rdev is Faulty while the In_sync replacement still sits in
	 * .replacement.  Arming then redirected a HEALTHY slot's I/O to the
	 * spare column mid-swap and lost durable writes (chaos harness, dcl
	 * m=4; a plain mdadm --replace with rk_dcl_auto=1 reproduces it every
	 * time, any m). */
	rdev = conf->disks[x].replacement;
	if (rdev && !test_bit(Faulty, &rdev->flags))
		return -EINVAL;

	/* first spare column not used by an active assignment */
	for (j = 0; j < (int)conf->dcl->s; j++) {
		for (i = 0; i < conf->nreb; i++)
			if (conf->reb[i].spare == j)
				break;
		if (i == conf->nreb)
			break;
	}

	spin_lock_irqsave(&conf->reb_win_lock, flags);
	conf->reb_win_base = 0;
	bitmap_zero(conf->reb_win_bits, conf->reb_win_size);
	atomic64_set(&conf->reb_win_waits, 0);
	WRITE_ONCE(conf->reb_fail_sector, U64_MAX);
	WRITE_ONCE(conf->reb_pop_stuck, false);
	conf->reb_next = U64_MAX;
	spin_unlock_irqrestore(&conf->reb_win_lock, flags);
	atomic64_set(&conf->reb_mark, 0);
	/* Publication order matters: the redirect readers run lock-free on
	 * the I/O path and gate on nreb — the entry fields (and reb_pop)
	 * must be globally visible BEFORE the count admits them, or a
	 * reader chains through a half-written entry (a zeroed entry
	 * matches healthy disk 0; a stale retired entry redirects a
	 * healthy replaced disk).  smp_store_release pairs with the
	 * smp_load_acquire in raidkm_dcl_redirect/chain_root. */
	conf->reb[conf->nreb].disk  = x;
	conf->reb[conf->nreb].spare = j;
	conf->reb[conf->nreb].state = RKDCL_ASSIGN_POPULATING;
	WRITE_ONCE(conf->reb_pop, conf->nreb);
	smp_store_release(&conf->nreb, conf->nreb + 1);
	err = raidkm_dcl_journal_write(conf, true);
	if (err) {
		/* Retract count-first (readers seeing the old count may
		 * still finish a walk over the valid POPULATING entry —
		 * benign: reads decode, writes are §1-idempotent). */
		smp_store_release(&conf->nreb, conf->nreb - 1);
		WRITE_ONCE(conf->reb_pop, -1);
		return err;
	}
	pr_info("md/raid:%s: declustered: population ARMED: disk %u -> spare col %d (%d assignment(s) active)\n",
		mdname(mddev), x, j, conf->nreb);
	set_bit(MD_RECOVERY_REQUESTED, &mddev->recovery);
	set_bit(MD_RECOVERY_SYNC, &mddev->recovery);
	set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
	md_wakeup_thread(mddev->thread);
	return 0;
}

static ssize_t
raidkm_store_dcl_populate(struct mddev *mddev, const char *page, size_t len)
{
	unsigned int x;
	int err;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	if (kstrtouint(page, 10, &x))
		return -EINVAL;

	err = mddev_lock(mddev);
	if (err)
		return err;
	err = raidkm_dcl_arm(mddev, x);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_dcl_populate = __ATTR(rk_dcl_populate, S_IRUGO | S_IWUSR,
			     raidkm_show_dcl_populate,
			     raidkm_store_dcl_populate);

/*
 * rk_dcl_auto: arm population automatically when a member fails.  The
 * error handler runs in a context that cannot journal the assignment, so
 * it only parks the failed slot in conf->reb_want; raid5d services it
 * through the same raidkm_dcl_arm() path as the sysfs store.  Off by
 * default and not persisted (matches other md tunables).
 */
static ssize_t
raidkm_show_dcl_auto(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	ssize_t ret = -ENODEV;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf && conf->dcl)
		ret = sprintf(page, "%d\n", conf->dcl_auto ? 1 : 0);
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_store_dcl_auto(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned int v;
	int err;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	if (kstrtouint(page, 10, &v) || v > 1)
		return -EINVAL;

	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf || !conf->dcl)
		err = -ENODEV;
	else
		conf->dcl_auto = v;
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_dcl_auto = __ATTR(rk_dcl_auto, S_IRUGO | S_IWUSR,
			 raidkm_show_dcl_auto,
			 raidkm_store_dcl_auto);

static int raid5_start_reshape(struct mddev *mddev);

/*
 * rk_dcl_reshape: trigger a declustered pool-expansion reshape (N -> N',
 * g/m/s fixed).  Write "<newN>:<newseed_hex>"; the new pool disks must already
 * be attached as spares (mdadm --add).  Validates + stages the new seed, then
 * drives check_reshape (grows conf->disks) + raid5_start_reshape under
 * mddev_lock — the same two steps mdadm's raid_disks/sync_action writes take.
 * v1 debug entry point; mdadm --grow productization is a follow-up.  Read back
 * reports the in-flight frontier row (or "idle").
 */
static ssize_t
raidkm_show_dcl_reshape(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	ssize_t ret = -ENODEV;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf && conf->dcl) {
		if (conf->prev_dcl)
			ret = sprintf(page, "reshaping N=%d->%d frontier_row=%llu\n",
				      conf->previous_raid_disks, conf->raid_disks,
				      (unsigned long long)conf->reshape_frontier_row);
		else
			ret = sprintf(page, "idle N=%d\n", conf->raid_disks);
	}
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_store_dcl_reshape(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned int newN, newlay = 0, g, s;
	unsigned long long newseed;
	bool backward = false;
	int nf, err;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	/* "<newN>:<seed_hex>[:<newlayout_hex>]" — the optional new layout word
	 * carries a group-geometry change (add-parity/add-data/spare-count);
	 * omit it for a pure pool expansion (g/m/s unchanged). */
	nf = sscanf(page, "%u:%llx:%x", &newN, &newseed, &newlay);
	if (nf < 2)
		return -EINVAL;

	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf || !conf->dcl) {
		err = -ENODEV;
		goto out;
	}
	if (nf < 3)
		newlay = (unsigned int)mddev->layout;
	/* the layout word must keep the declustered bit: a non-dcl word would
	 * misroute the (delta_disks == 0) spare-count case down the classic
	 * in-place-reshape path in raid5_run / check_reshape.  It must also
	 * keep the native-checksum bit: a reshape only moves/re-keys CRCs, it
	 * cannot enable or disable the feature — a word missing the bit would
	 * silently drop checksumming when finish_reshape persists it. */
	if (!raidkm_layout_is_dcl((int)newlay) ||
	    raidkm_layout_has_csum((int)newlay) !=
	    raidkm_layout_has_csum(mddev->layout)) {
		err = -EINVAL;
		goto out;
	}
	g = RAIDKM_LAYOUT_DCL_G(newlay);
	s = RAIDKM_LAYOUT_DCL_S(newlay);
	/* newN == raid_disks is allowed for a spare-count change (only the
	 * layout word / s moves); newN > raid_disks grows the pool; newN <
	 * raid_disks is a POOL SHRINK (validated below). */
	if (!g || (newN - s) % g ||
	    (newN == (unsigned int)conf->raid_disks &&
	     newlay == (unsigned int)mddev->layout)) {
		err = -EINVAL;
		goto out;
	}
	/*
	 * Capacity ~ ngroups * k.  A pool shrink (or a spare-count increase)
	 * lowers ngroups and therefore shrinks the array — a BACKWARD reshape
	 * (dcl-shrink-design.md).  v1 supports the pool shrink by exactly one
	 * group (newN == N - g, layout word fixed), gated array-size-first:
	 * the in-use array size must already fit the smaller geometry, so the
	 * backward migration never walks over live tail data.  Spare-count
	 * increase is still deferred.  Spare-count decrease, add-parity,
	 * add-data and pool expansion keep or grow the data-column count and
	 * run forward as before.
	 */
	{
		unsigned int nm = raidkm_layout_m(newlay);
		unsigned int new_ng = (newN - s) / g;

		if (g <= nm || new_ng == 0) {
			err = -EINVAL;
			goto out;
		}
		backward = new_ng * (g - nm) <
			(unsigned int)conf->dcl->ngroups *
			(unsigned int)conf->dcl->k;
		/* spare-count INCREASE: backward with a fixed device set
		 * (newN == N).  Only s may move — a g/m change at fixed N is
		 * not a supported transition in either direction. */
		if (backward && newN == (unsigned int)conf->raid_disks &&
		    (g != (unsigned int)conf->dcl->g ||
		     nm != (unsigned int)conf->dcl->m)) {
			err = -EINVAL;
			goto out;
		}
		if (newN < (unsigned int)conf->raid_disks &&
		    (newlay != (unsigned int)mddev->layout ||
		     newN != (unsigned int)conf->raid_disks - g)) {
			pr_warn("md/raid:%s: declustered: v1 pool shrink removes exactly one group (N %u -> %u, g=%u fixed layout); got N=%u layout %#x\n",
				mdname(mddev), conf->raid_disks,
				conf->raid_disks - g, g, newN, newlay);
			err = -EINVAL;
			goto out;
		}
		if (backward) {
			sector_t rows = mddev->dev_sectors, newcap;

			sector_div(rows, mddev->chunk_sectors);
			newcap = rows * new_ng * (g - nm) *
				(sector_t)mddev->chunk_sectors;
			if (mddev->array_sectors > newcap) {
				pr_warn("md/raid:%s: declustered shrink needs array-size-first: array is %llu sectors but the new geometry holds %llu; shrink the fs, then set --array-size before reshaping\n",
					mdname(mddev),
					(unsigned long long)mddev->array_sectors,
					(unsigned long long)newcap);
				err = -ENOSPC;
				goto out;
			}
		}
	}
	if (mddev->reshape_position != MaxSector || conf->prev_dcl) {
		err = -EBUSY;			/* a reshape is already in flight */
		goto out;
	}
	/*
	 * Every layout-word-changing reshape (add-parity / add-data /
	 * spare-count) runs ONLINE: the stripe path serves the un-migrated
	 * region with previous-geometry stripes (built at the OLD group
	 * width; see make_stripe_request / raidkm_sh_dcl_prev), exactly as
	 * pool expansion always has.  NATIVE-CSUM arrays included (design
	 * §7c): CRC keying on the stripe path is sh-keyed, the band's
	 * post-COMMIT re-key runs inside the row's claim/quiesce bracket,
	 * and ahead-region keys are disjoint from the band's by the §3
	 * overlap argument — no offline exception remains.
	 */
	conf->reshape_new_seed = newseed;
	mddev->delta_disks = (int)newN - conf->raid_disks;
	/* a capacity-shrinking transition walks backward; md-core only arms
	 * this on the raid_disks sysfs path (update_raid_disks), which this
	 * trigger bypasses — and the spare-count case has delta_disks == 0,
	 * which md-core would never flag.  ahead_of_reshape()'s LOC routing
	 * and the descending progress semantics both key on it. */
	if (backward)
		mddev->reshape_backwards = 1;
	mddev->new_layout = (int)newlay;
	mddev->new_chunk_sectors = mddev->chunk_sectors;
	mddev->new_level = mddev->level;
	err = mddev->pers->check_reshape(mddev);	/* grows conf->disks */
	if (err) {
		mddev->delta_disks = 0;
		mddev->reshape_backwards = 0;
		goto out;
	}
	err = raid5_start_reshape(mddev);
	if (err) {
		mddev->delta_disks = 0;
		mddev->reshape_backwards = 0;
	}
out:
	mddev_unlock(mddev);
	if (!err)
		md_wakeup_thread(mddev->thread);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_dcl_reshape = __ATTR(rk_dcl_reshape, S_IRUGO | S_IWUSR,
			    raidkm_show_dcl_reshape,
			    raidkm_store_dcl_reshape);

static ssize_t
stripe_cache_active_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf = mddev->private;
	if (conf)
		return sprintf(page, "%d\n", atomic_read(&conf->active_stripes));
	else
		return 0;
}

static struct md_sysfs_entry
raid5_stripecache_active = __ATTR_RO(stripe_cache_active);

static ssize_t
healed_blocks_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf = mddev->private;
	if (conf)
		return sprintf(page, "%llu\n",
			       (unsigned long long)atomic64_read(&conf->healed_blocks));
	else
		return 0;
}

/*
 * Cumulative count of blocks this array has self-healed: located as
 * corrupt/unreadable (e.g. dm-integrity / T10-PI flagged silent corruption)
 * and repaired by reconstructing from parity and rewriting the good block.
 * Distinct from md's mismatch_cnt (parity inconsistencies).  Covers read-path
 * heals (any m) and m>2 scrub heals; see the r5conf.healed_blocks comment.
 */
static struct md_sysfs_entry
raid5_healed_blocks = __ATTR_RO(healed_blocks);

static ssize_t
raid5_show_group_thread_cnt(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;
	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", conf->worker_cnt_per_group);
	spin_unlock(&mddev->lock);
	return ret;
}

static int alloc_thread_groups(struct r5conf *conf, int cnt,
			       int *group_cnt,
			       struct r5worker_group **worker_groups);
static void free_worker_groups(struct r5worker_group *groups, int group_cnt);

/*
 * Replace conf->worker_groups (group_thread_cnt, worker_thread_cnt).  Caller
 * holds mddev_suspend_and_lock().
 *
 * raid5_quiesce() first: since 6.12 mddev_suspend() drains active_io only and
 * no longer calls pers->quiesce, so an in-flight sync/check -- which holds
 * no active_io reference -- keeps queueing stripes on the worker-group
 * lists; the swap would strand them (permanently active: the stripe cache
 * runs dry and raid5_get_active_stripe() deadlocks).  raid5_quiesce() parks
 * the sync thread and waits for active_stripes == 0.
 *
 * Then flush raidkmwq WHILE THE OLD GROUPS ARE STILL PUBLISHED.
 * active_stripes == 0 does not mean no work is pending: each
 * raid5_wakeup_stripe_thread() queues up to worker_cnt_per_group extra
 * workers (128 by default) when a group's list grows -- a resync starting
 * does that -- and those run later, finding nothing.  Run after the swap,
 * such a worker computed its group index against the NEW array
 * (raid5_do_work: group - conf->worker_groups), a wild index, and
 * handle_active_stripes() took a list head from it: GPF (a field report: writing
 * group_thread_cnt 128 -> 16 as the post-assemble resync started).  With
 * the array quiesced nothing can queue new work, so after this flush no
 * work refers to the old groups and the swap is safe.  (The flush AFTER the
 * swap, 882132f, closed a wakeup-after-flush window that only existed
 * without the quiesce; it stays as a backstop before the free: a rare
 * sysfs write can afford the second wait.)
 */
#ifdef RAIDKM_FAULT_INJECT
/* testing only (raidkm-test-gtc-swap.sh G3, GS_NEG=1): the order that crashed,
 * swap before the drain.  Fault-inject builds only: on a production module
 * it would let root switch the fix off. */
static bool gtc_test_old_order;
module_param(gtc_test_old_order, bool, 0644);
MODULE_PARM_DESC(gtc_test_old_order,
		 "TESTING ONLY: swap the worker groups before draining raidkmwq (the order that crashed)");
#else
#define gtc_test_old_order false
#endif

static void raidkm_swap_worker_groups(struct mddev *mddev, struct r5conf *conf,
				      int per_group, int group_cnt,
				      struct r5worker_group *new_groups)
{
	struct r5worker_group *old_groups = conf->worker_groups;
	int old_cnt = conf->group_cnt;

	raid5_quiesce(mddev, true);
	if (!gtc_test_old_order)
		flush_workqueue(raid5_wq);
	spin_lock_irq(&conf->device_lock);
	conf->group_cnt = group_cnt;
	conf->worker_cnt_per_group = per_group;
	conf->worker_groups = new_groups;
	spin_unlock_irq(&conf->device_lock);
	flush_workqueue(raid5_wq);
	free_worker_groups(old_groups, old_cnt);
	raid5_quiesce(mddev, false);
}

static ssize_t
raid5_store_group_thread_cnt(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned int new;
	int err;
	struct r5worker_group *new_groups;
	int group_cnt;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	if (kstrtouint(page, 10, &new))
		return -EINVAL;
	/* 8192 should be big enough */
	if (new > 8192)
		return -EINVAL;
	if (raid5_tunable_is(mddev, R5T_WORKER_CNT_PER_GROUP, new))
		return len;

	err = mddev_suspend_and_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else if (new != conf->worker_cnt_per_group) {
		err = alloc_thread_groups(conf, new, &group_cnt, &new_groups);
		if (!err)
			raidkm_swap_worker_groups(mddev, conf, new, group_cnt,
						  new_groups);
	}
	mddev_unlock_and_resume(mddev);

	return err ?: len;
}

static struct md_sysfs_entry
raid5_group_thread_cnt = __ATTR(group_thread_cnt, S_IRUGO | S_IWUSR,
				raid5_show_group_thread_cnt,
				raid5_store_group_thread_cnt);

/*
 * worker_thread_cnt: the same setting expressed as TOTAL worker threads,
 * which is the natural mental model for users ("I want N parallel workers").
 * Reads return worker_cnt_per_group * group_cnt; writes divide by the number
 * of groups (= nr_node_ids, what alloc_thread_groups() picks: the node-ID
 * range, not num_possible_nodes(), which is smaller on a sparse possible
 * map), rounding up so the array gets AT LEAST the requested total.  This is a
 * raidkm-specific alias for group_thread_cnt; both are R/W and refer to the
 * same underlying state.
 */
static ssize_t
raid5_show_worker_thread_cnt(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;
	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n",
			      conf->worker_cnt_per_group * conf->group_cnt);
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raid5_store_worker_thread_cnt(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned int new_total, new_per_group, nodes;
	int err;
	struct r5worker_group *new_groups;
	int group_cnt;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	if (kstrtouint(page, 10, &new_total))
		return -EINVAL;
	if (new_total > 8192)
		return -EINVAL;

	nodes = nr_node_ids;	/* the group count, as the show multiplies by */
	if (new_total == 0)
		new_per_group = 0;
	else
		/* round up so total >= requested */
		new_per_group = (new_total + nodes - 1) / nodes;
	if (raid5_tunable_is(mddev, R5T_WORKER_CNT_PER_GROUP, new_per_group))
		return len;

	err = mddev_suspend_and_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf) {
		err = -ENODEV;
		goto out;
	}

	if (new_per_group != conf->worker_cnt_per_group) {
		err = alloc_thread_groups(conf, new_per_group,
					  &group_cnt, &new_groups);
		if (!err)
			raidkm_swap_worker_groups(mddev, conf, new_per_group,
						  group_cnt, new_groups);
	}
out:
	mddev_unlock_and_resume(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raid5_worker_thread_cnt = __ATTR(worker_thread_cnt, S_IRUGO | S_IWUSR,
				 raid5_show_worker_thread_cnt,
				 raid5_store_worker_thread_cnt);

#ifdef RAIDKM_FAULT_INJECT
/*
 * raidkm_reshape_inject — debug knob for the COW-staged reshape crash tests
 * (tools/raidkm-test-reshape-crash.sh).  Format: "<band>:<phase>:<action>",
 * or "off"/empty to disarm.  See raid_km_reshape.h for the contract.  The
 * reshape thread consults raidkm_reshape_inject_decide() at each phase boundary
 * and parks (and, for "torn", torn-writes the next step) when the point matches.
 */
static const char *raidkm_phase_name(enum raidkm_reshape_phase p)
{
	switch (p) {
	case RAIDKM_PH_STAGE:	return "STAGE";
	case RAIDKM_PH_COMMIT:	return "COMMIT";
	case RAIDKM_PH_DONE:	return "DONE";
	case RAIDKM_PH_FINALIZE: return "FINALIZE";
	default:		return "IDLE";
	}
}

static int raidkm_parse_phase(const char *s, enum raidkm_reshape_phase *out)
{
	if (sysfs_streq(s, "STAGE"))	*out = RAIDKM_PH_STAGE;
	else if (sysfs_streq(s, "COMMIT"))	*out = RAIDKM_PH_COMMIT;
	else if (sysfs_streq(s, "DONE"))	*out = RAIDKM_PH_DONE;
	else if (sysfs_streq(s, "FINALIZE"))	*out = RAIDKM_PH_FINALIZE;
	else return -EINVAL;
	return 0;
}

static int raidkm_parse_band(const char *s, long *out)
{
	if (sysfs_streq(s, "first"))	{ *out = RAIDKM_INJ_BAND_FIRST; return 0; }
	if (sysfs_streq(s, "last"))	{ *out = RAIDKM_INJ_BAND_LAST;  return 0; }
	if (sysfs_streq(s, "mid"))	{ *out = RAIDKM_INJ_BAND_MID;   return 0; }
	return kstrtol(s, 10, out) ? -EINVAL : 0;
}

static ssize_t
raidkm_reshape_inject_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	struct raidkm_reshape_inject *inj;
	int ret;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (!conf || !is_raidkm(conf)) {
		ret = sprintf(page, "off\n");
	} else {
		inj = &conf->reshape_inject;
		if (inj->parked)
			ret = sprintf(page, "parked@%ld:%s\n", inj->parked_band,
				      raidkm_phase_name(inj->parked_phase));
		else if (inj->action != RAIDKM_INJ_OFF)
			ret = sprintf(page, "armed %ld:%s:%s\n", inj->band,
				      raidkm_phase_name(inj->phase),
				      inj->action == RAIDKM_INJ_TORN ? "torn" : "hang");
		else
			ret = sprintf(page, "off\n");
	}
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_reshape_inject_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	char buf[64], *p, *tok;
	long band;
	enum raidkm_reshape_phase phase;
	enum raidkm_inject_action action;
	int err;

	if (len >= sizeof(buf))
		return -EINVAL;
	memcpy(buf, page, len);
	buf[len] = '\0';
	p = strim(buf);

	if (*p == '\0' || sysfs_streq(p, "off")) {
		band = RAIDKM_INJ_BAND_FIRST;
		phase = RAIDKM_PH_IDLE;
		action = RAIDKM_INJ_OFF;
	} else {
		tok = strsep(&p, ":");
		if (!tok || raidkm_parse_band(tok, &band))
			return -EINVAL;
		tok = strsep(&p, ":");
		if (!tok || raidkm_parse_phase(tok, &phase))
			return -EINVAL;
		tok = strsep(&p, ":");
		if (!tok)
			return -EINVAL;
		if (sysfs_streq(tok, "hang"))		action = RAIDKM_INJ_HANG;
		else if (sysfs_streq(tok, "torn"))	action = RAIDKM_INJ_TORN;
		else return -EINVAL;
	}

	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf || !is_raidkm(conf)) {
		err = -ENODEV;
	} else {
		spin_lock_irq(&conf->device_lock);
		conf->reshape_inject.band = band;
		conf->reshape_inject.phase = phase;
		conf->reshape_inject.action = action;
		conf->reshape_inject.parked = false;
		spin_unlock_irq(&conf->device_lock);
	}
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_reshape_inject = __ATTR(raidkm_reshape_inject, S_IRUGO | S_IWUSR,
			       raidkm_reshape_inject_show,
			       raidkm_reshape_inject_store);

/*
 * Consulted by the reshape thread after it has durably written @phase's journal
 * record for the band at ordinal @band_idx (with @last_band the final ordinal).
 * Returns the action to take: OFF (proceed), HANG (park here), or TORN (the
 * caller torn-writes the next step, then parks).  Marks the parked state so the
 * sysfs read-back reports "parked@<band>:<phase>".  Caller holds no conf lock.
 */
static enum raidkm_inject_action __maybe_unused
raidkm_reshape_inject_decide(struct r5conf *conf, long band_idx, long last_band,
			     enum raidkm_reshape_phase phase)
{
	struct raidkm_reshape_inject *inj = &conf->reshape_inject;
	long want;
	enum raidkm_inject_action action;

	if (inj->action == RAIDKM_INJ_OFF || inj->phase != phase)
		return RAIDKM_INJ_OFF;

	switch (inj->band) {
	case RAIDKM_INJ_BAND_LAST:	want = last_band;	break;
	case RAIDKM_INJ_BAND_MID:	want = last_band / 2;	break;
	default:			want = inj->band;	break;
	}
	if (band_idx != want)
		return RAIDKM_INJ_OFF;

	action = inj->action;
	spin_lock_irq(&conf->device_lock);
	inj->parked = true;
	inj->parked_band = band_idx;
	inj->parked_phase = phase;
	spin_unlock_irq(&conf->device_lock);
	pr_warn("md/raidkm:%s: reshape fault-inject %s at band %ld phase %s\n",
		mdname(conf->mddev),
		action == RAIDKM_INJ_TORN ? "torn" : "hang",
		band_idx, raidkm_phase_name(phase));
	return action;
}

/*
 * raidkm_reshape_jtest — DEBUG self-test of the journal/scratch primitives
 * (raid_km-reshape.c).  Writing a value runs jwrite(COMMIT, seq) + jread and
 * logs PASS/FAIL; reading shows the current on-disk record.  DESTRUCTIVE: it
 * writes to the scratch zone (presently the data-region tail), so run it only
 * on a throwaway array.
 */
static ssize_t
raidkm_reshape_jtest_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf = mddev->private;
	struct raidkm_reshape_journal rj;
	int err;

	if (!conf || !is_raidkm(conf))
		return sprintf(page, "n/a\n");
	err = raidkm_reshape_jread(conf, &rj);
	if (err)
		return sprintf(page, "no-record (%d)\n", err);
	return sprintf(page,
		       "seq=%llu phase=%s band=%llu chunks=%u dcsum=0x%08x pos=%llu\n",
		       le64_to_cpu(rj.seq), raidkm_phase_name(le32_to_cpu(rj.phase)),
		       le64_to_cpu(rj.band_start_chunk), le32_to_cpu(rj.band_chunks),
		       le32_to_cpu(rj.data_csum), le64_to_cpu(rj.reshape_position));
}

static ssize_t
raidkm_reshape_jtest_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	struct raidkm_reshape_ctx ctx = {};
	struct raidkm_reshape_journal rj;
	u64 seq = 1;
	int err;
	bool ok;

	if (kstrtou64(page, 10, &seq))
		seq = 1;

	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf || !is_raidkm(conf)) {
		mddev_unlock(mddev);
		return -ENODEV;
	}
	ctx.jseq		= seq;
	ctx.old_m		= conf->prev_m;
	ctx.new_m		= conf->m;
	ctx.old_raid_disks	= conf->raid_disks;
	ctx.new_raid_disks	= conf->raid_disks + 1;
	ctx.chunk_sectors	= conf->chunk_sectors;

	err = raidkm_reshape_jwrite(conf, &ctx, RAIDKM_PH_COMMIT,
				    42, 12, 0xdeadbeefu, 4096);
	if (!err)
		err = raidkm_reshape_jread(conf, &rj);
	mddev_unlock(mddev);

	if (err) {
		pr_warn("md/raidkm:%s: jtest I/O failed (%d)\n", mdname(mddev), err);
		return err;
	}
	ok = le64_to_cpu(rj.seq) == seq &&
	     le32_to_cpu(rj.phase) == RAIDKM_PH_COMMIT &&
	     le64_to_cpu(rj.band_start_chunk) == 42 &&
	     le32_to_cpu(rj.band_chunks) == 12 &&
	     le32_to_cpu(rj.data_csum) == 0xdeadbeefu &&
	     le64_to_cpu(rj.reshape_position) == 4096;
	pr_warn("md/raidkm:%s: jtest seq=%llu %s (read seq=%llu phase=%s band=%llu csum=0x%08x)\n",
		mdname(mddev), seq, ok ? "PASS" : "FAIL",
		le64_to_cpu(rj.seq), raidkm_phase_name(le32_to_cpu(rj.phase)),
		le64_to_cpu(rj.band_start_chunk), le32_to_cpu(rj.data_csum));
	return ok ? len : -EIO;
}

static struct md_sysfs_entry
raidkm_reshape_jtest = __ATTR(raidkm_reshape_jtest, S_IRUGO | S_IWUSR,
			      raidkm_reshape_jtest_show,
			      raidkm_reshape_jtest_store);

/*
 * raidkm_reshape_maptest — DEBUG check of the band/row geometry engine
 * (raidkm_reshape_row_layout).  Reading validates, for both the current geometry
 * and the would-be add-parity target (m+1, raid_disks+1), that every row's data
 * + parity slots form a permutation of 0..N-1 and that rotating parity hits every
 * disk; reports PASS/FAIL plus a sample row (old vs new).
 */
static bool raidkm_geom_ok(int raid_disks, int m, bool rotating)
{
	int ds[RAIDKM_MAX_STRIPE_DISKS], ps[RAIDKM_MAX_STRIPE_DISKS];
	int seen[RAIDKM_MAX_STRIPE_DISKS], pd_hist[RAIDKM_MAX_STRIPE_DISKS];
	int k = raid_disks - m, row, i, covered = 0;

	if (raid_disks > RAIDKM_MAX_STRIPE_DISKS || k < 1 || m < 1)
		return false;
	memset(pd_hist, 0, sizeof(pd_hist));
	for (row = 0; row < raid_disks; row++) {
		raidkm_reshape_row_layout(raid_disks, m, rotating, row, ds, ps);
		memset(seen, 0, sizeof(seen));
		for (i = 0; i < k; i++)
			if (ds[i] < 0 || ds[i] >= raid_disks || seen[ds[i]]++)
				return false;
		for (i = 0; i < m; i++)
			if (ps[i] < 0 || ps[i] >= raid_disks || seen[ps[i]]++)
				return false;
		for (i = 0; i < raid_disks; i++)
			if (seen[i] != 1)		/* every slot covered once */
				return false;
		pd_hist[ps[0]] = 1;			/* pd_idx == parity slot 0 */
	}
	if (rotating) {
		for (i = 0; i < raid_disks; i++)
			covered += pd_hist[i];
		if (covered != raid_disks)		/* rotation hits every disk */
			return false;
	}
	return true;
}

static ssize_t
raidkm_reshape_maptest_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf = mddev->private;
	int N, m, k, i, len = 0;
	int ds[RAIDKM_MAX_STRIPE_DISKS], ps[RAIDKM_MAX_STRIPE_DISKS];
	bool rot, old_ok, new_ok;

	if (!conf || !is_raidkm(conf))
		return sprintf(page, "n/a\n");
	N = conf->raid_disks;
	m = conf->m;
	rot = conf->rotating;
	k = N - m;

	old_ok = raidkm_geom_ok(N, m, rot);
	new_ok = raidkm_geom_ok(N + 1, m + 1, rot);

	len += sprintf(page + len, "current   N=%d m=%d %s: %s\n", N, m,
		       rot ? "rotating" : "parity-N", old_ok ? "PASS" : "FAIL");
	len += sprintf(page + len, "addparity N=%d m=%d %s: %s\n", N + 1, m + 1,
		       rot ? "rotating" : "parity-N", new_ok ? "PASS" : "FAIL");

	raidkm_reshape_row_layout(N, m, rot, 1, ds, ps);
	len += sprintf(page + len, "row1 old  data[");
	for (i = 0; i < k; i++)
		len += sprintf(page + len, "%d ", ds[i]);
	len += sprintf(page + len, "] parity[");
	for (i = 0; i < m; i++)
		len += sprintf(page + len, "%d ", ps[i]);
	len += sprintf(page + len, "]\n");

	raidkm_reshape_row_layout(N + 1, m + 1, rot, 1, ds, ps);
	len += sprintf(page + len, "row1 new  data[");
	for (i = 0; i < k; i++)
		len += sprintf(page + len, "%d ", ds[i]);
	len += sprintf(page + len, "] parity[");
	for (i = 0; i < m + 1; i++)
		len += sprintf(page + len, "%d ", ps[i]);
	len += sprintf(page + len, "]\n");
	return len;
}

static struct md_sysfs_entry
raidkm_reshape_maptest = __ATTR(raidkm_reshape_maptest, S_IRUGO,
				raidkm_reshape_maptest_show, NULL);

/*
 * raidkm_reshape_start — DEBUG trigger for an online add-parity (m -> m+1)
 * reshape, so the COW migration can be driven/tested without mdadm changes.
 * Prerequisite: the +1 parity disk has already been attached as a spare
 * (mdadm --add).  Sets the new geometry and invokes check_reshape +
 * start_reshape via the personality, which sets prev_m/m, builds the new EC
 * tables, promotes the spare, and arms MD_RECOVERY_RESHAPE.
 */
static ssize_t
raidkm_reshape_start_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	int saved_layout, err;

	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf || !is_raidkm(conf)) {
		err = -ENODEV; goto out;
	}
	if (conf->m >= RAIDKM_MAX_M) {
		err = -EINVAL; goto out;
	}
	if (mddev->reshape_position != MaxSector) {
		err = -EBUSY; goto out;
	}
	/*
	 * Scratch-headroom validation (data_offset gap on every member) is
	 * done by raidkm_check_reshape below.
	 */
	saved_layout = mddev->layout;
	mddev->new_level = mddev->level;
	mddev->new_layout = (conf->m + 1) |
		(conf->rotating ? RAIDKM_LAYOUT_ROTATING : 0);
	mddev->new_chunk_sectors = mddev->chunk_sectors;
	mddev->delta_disks = 1;
	mddev->reshape_backwards = 0;

	err = mddev->pers->check_reshape(mddev);
	if (err)
		goto reset;
	err = mddev->pers->start_reshape(mddev);
	if (err)
		goto reset;

	md_wakeup_thread(mddev->thread);
	err = 0;
	goto out;
reset:
	mddev->new_layout = saved_layout;
	mddev->delta_disks = 0;
out:
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_reshape_start = __ATTR(raidkm_reshape_start, S_IWUSR,
			      NULL, raidkm_reshape_start_store);
#endif /* RAIDKM_FAULT_INJECT */

static ssize_t
raidkm_row_dread_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->row_dread));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_row_dread_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	if (kstrtoul(page, 10, &new))
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		WRITE_ONCE(conf->row_dread, !!new);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_row_dread_entry = __ATTR(rk_row_dread, S_IRUGO | S_IWUSR,
				raidkm_row_dread_show, raidkm_row_dread_store);

/* lost list: its counters, and the blocks on it ("member msect" lines) */
static ssize_t
raidkm_lost_attr_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = raidkm_lost_show(conf, page);
	spin_unlock(&mddev->lock);
	return ret;
}

static struct md_sysfs_entry
raidkm_lost_entry = __ATTR(rk_lost, S_IRUGO, raidkm_lost_attr_show, NULL);

static ssize_t
raidkm_lost_list_attr_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = raidkm_lost_list_show(conf, page);
	spin_unlock(&mddev->lock);
	return ret;
}

static struct md_sysfs_entry
raidkm_lost_list_entry = __ATTR(rk_lost_list, S_IRUGO,
				raidkm_lost_list_attr_show, NULL);

static ssize_t
raidkm_stash_attr_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = raidkm_stash_show(conf, page);
	spin_unlock(&mddev->lock);
	return ret;
}

static struct md_sysfs_entry
raidkm_stash_entry = __ATTR(rk_stash, S_IRUGO, raidkm_stash_attr_show, NULL);

/* md/rk_stash_seed: mark rows in the metadata-row map ("<start> <sectors>"
 * per line, array sectors); write only */
static ssize_t
raidkm_stash_seed_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	int err;

	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	err = conf ? raidkm_stash_map_seed(conf, page, len) : -ENODEV;
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_stash_seed_entry = __ATTR(rk_stash_seed, S_IWUSR, NULL,
				 raidkm_stash_seed_store);

static ssize_t
raidkm_row_write_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->row_write));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_row_write_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	if (kstrtoul(page, 10, &new))
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf) {
		err = -ENODEV;
	} else {
		WRITE_ONCE(conf->row_write, !!new);
		/* off: give back the idle contexts; rows in flight give
		 * theirs back as they finish (raidkm_row_wctx_put) */
		if (!new)
			raidkm_row_wctx_free_idle(conf);
	}
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_row_write_entry = __ATTR(rk_row_write, S_IRUGO | S_IWUSR,
				raidkm_row_write_show, raidkm_row_write_store);

static struct md_sysfs_entry
raidkm_rowmap_entry = __ATTR(rk_rowmap, S_IRUGO | S_IWUSR,
			     raidkm_rowmap_show, raidkm_rowmap_store);

static struct md_sysfs_entry
raidkm_snap_entry = __ATTR(rk_snap, S_IRUGO | S_IWUSR,
			   raidkm_snap_show, raidkm_snap_store);

static ssize_t
raidkm_row_write_depth_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->row_write_depth));
	spin_unlock(&mddev->lock);
	return ret;
}

/* rows the row path keeps in flight; each holds m chunk-sized parity buffers */
static ssize_t
raidkm_row_write_depth_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE)
		return -EINVAL;
	/* 0: back to the auto depth, which a reshape recomputes */
	if (kstrtoul(page, 10, &new) || new > RK_ROW_WRITE_DEPTH_MAX)
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf) {
		err = -ENODEV;
	} else {
		/* the lock orders this against end_reshape's recompute
		 * (raidkm_update_row_limits), which has no mddev lock */
		spin_lock(&conf->row_wctx_lock);
		conf->row_write_depth_auto = !new;
		WRITE_ONCE(conf->row_write_depth,
			   new ?: raidkm_row_write_depth_auto(conf));
		spin_unlock(&conf->row_wctx_lock);
		/* a smaller pool shrinks as contexts come back */
		raidkm_row_wctx_free_idle(conf);
	}
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_row_write_depth_entry = __ATTR(rk_row_write_depth, S_IRUGO | S_IWUSR,
				      raidkm_row_write_depth_show,
				      raidkm_row_write_depth_store);

static ssize_t
raidkm_row_rebuild_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->row_rebuild));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_row_rebuild_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE || kstrtoul(page, 10, &new) || new > 1)
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		/* read once per sync step; a change lands on the next chunk */
		WRITE_ONCE(conf->row_rebuild, !!new);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_row_rebuild_entry = __ATTR(rk_row_rebuild, S_IRUGO | S_IWUSR,
				  raidkm_row_rebuild_show,
				  raidkm_row_rebuild_store);

static ssize_t
raidkm_row_sync_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->row_sync));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_row_sync_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE || kstrtoul(page, 10, &new) || new > 1)
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		/* read once per sync step: a change under a running pass
		 * drains the window and lands on the next chunk */
		WRITE_ONCE(conf->row_sync, !!new);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_row_sync_entry = __ATTR(rk_row_sync, S_IRUGO | S_IWUSR,
			       raidkm_row_sync_show,
			       raidkm_row_sync_store);

static ssize_t
raidkm_row_rebuild_workers_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->row_rb_workers));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_row_rebuild_workers_store(struct mddev *mddev, const char *page,
				 size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE || kstrtoul(page, 10, &new) ||
	    new < 1 || new > RK_ROW_REBUILD_WORKERS_MAX)
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		/* the sync thread rebuilds its buffer set on the next band;
		 * RK_ROW_RB_BUDGET can still trim what it gets, which
		 * rk_row_stats reports as rebuild_set_workers */
		WRITE_ONCE(conf->row_rb_workers, (int)new);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_row_rebuild_workers_entry = __ATTR(rk_row_rebuild_workers,
					  S_IRUGO | S_IWUSR,
					  raidkm_row_rebuild_workers_show,
					  raidkm_row_rebuild_workers_store);

static ssize_t
raidkm_dcl_row_rebuild_workers_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->dcl_row_rb_workers));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_dcl_row_rebuild_workers_store(struct mddev *mddev, const char *page,
				     size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE || kstrtoul(page, 10, &new) ||
	    new < 1 || new > RK_ROW_REBUILD_WORKERS_MAX)
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		/* as rk_row_rebuild_workers: taken on the next sync step,
		 * trimmed by the buffer budget and the stripe-cache cap */
		WRITE_ONCE(conf->dcl_row_rb_workers, (int)new);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_dcl_row_rebuild_workers_entry = __ATTR(rk_dcl_row_rebuild_workers,
					      S_IRUGO | S_IWUSR,
					      raidkm_dcl_row_rebuild_workers_show,
					      raidkm_dcl_row_rebuild_workers_store);

static ssize_t
raidkm_row_rebuild_window_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->row_rb_window));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_row_rebuild_window_store(struct mddev *mddev, const char *page,
				size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE || kstrtoul(page, 10, &new) ||
	    new > RK_ROW_REBUILD_WINDOW_MAX)
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		/* live: the sync thread drains the window it has and starts
		 * the next one at this size (0: back to synchronous bands) */
		WRITE_ONCE(conf->row_rb_window, (int)new);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_row_rebuild_window_entry = __ATTR(rk_row_rebuild_window,
					 S_IRUGO | S_IWUSR,
					 raidkm_row_rebuild_window_show,
					 raidkm_row_rebuild_window_store);

static ssize_t
raidkm_dcl_row_rebuild_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->dcl_row_rebuild));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_dcl_row_rebuild_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE || kstrtoul(page, 10, &new) || new > 1)
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		/* read once per population address; a change lands on the
		 * next row, and each row is complete before the mark moves */
		WRITE_ONCE(conf->dcl_row_rebuild, !!new);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_dcl_row_rebuild_entry = __ATTR(rk_dcl_row_rebuild, S_IRUGO | S_IWUSR,
				      raidkm_dcl_row_rebuild_show,
				      raidkm_dcl_row_rebuild_store);

static ssize_t
raidkm_row_rebuild_pace_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0, rate;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (!conf) {
		spin_unlock(&mddev->lock);
		return 0;
	}
	rate = READ_ONCE(conf->row_rb_pace);
	if (!rate)
		ret = sprintf(page, "0\n");
	else if (mddev->gendisk && !blk_queue_io_stat(mddev->gendisk->queue))
		/*
		 * Without iostats md accounts no foreground bios, so we cannot
		 * see an idle array and the ceiling applies at all times: say
		 * so rather than let the number imply otherwise.
		 */
		ret = sprintf(page, "%d (iostats off: paced even when idle)\n",
			      rate);
	else
		ret = sprintf(page, "%d\n", rate);
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_row_rebuild_pace_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	/* KB/s, like md's own speed limits; 0 is off */
	if (len >= PAGE_SIZE || kstrtoul(page, 10, &new) ||
	    new > (unsigned long)INT_MAX / 2)
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		/* read once per band */
		WRITE_ONCE(conf->row_rb_pace, (int)new);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_row_rebuild_pace_entry = __ATTR(rk_row_rebuild_pace, S_IRUGO | S_IWUSR,
				       raidkm_row_rebuild_pace_show,
				       raidkm_row_rebuild_pace_store);

static ssize_t
raidkm_batch_mparity_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->batch_mparity));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_batch_mparity_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long new;
	int err;

	if (len >= PAGE_SIZE || kstrtoul(page, 10, &new) || new > 1)
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		/* stripe_can_batch() reads it per stripe; a change takes
		 * effect on the next write, mixed batching is harmless */
		WRITE_ONCE(conf->batch_mparity, !!new);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_batch_mparity_entry = __ATTR(rk_batch_mparity, S_IRUGO | S_IWUSR,
				    raidkm_batch_mparity_show,
				    raidkm_batch_mparity_store);

static ssize_t
raidkm_row_stats_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page,
			      "dread_done %lld\ndread_bypass %lld\ndread_raced %lld\ndread_declined %lld\ndread_csum_bad %lld\nrebuild_done %lld\nrebuild_declined %lld\nrebuild_csum_bad %lld\ndread_wide %lld\nrebuild_band_nomem %lld\nrebuild_stripe_chunks %lld\nrebuild_set_workers %d\nrebuild_set_page_bufs %d\nrebuild_unclaimed %lld\nrebuild_head_wait_ms %lld\nrebuild_retries %lld\nrebuild_head_timeouts %lld\ndelayed_parked %lld\ndelayed_aged %lld\nsync_token_regrant %lld\noverlap_slow %lld\nwrite_done %lld\nwrite_busy %lld\nwrite_nobuf %lld\nwrite_declined %lld\nwrite_errors %lld\nsync_done %lld\nsync_declined %lld\nsync_csum_bad %lld\nsync_stripe_chunks %lld\nsync_mismatch_blocks %lld\nsync_parity_writes %lld\nwrite_degraded %lld\n",
			      (long long)atomic64_read(&conf->row_dread_done),
			      (long long)atomic64_read(&conf->row_dread_bypass),
			      (long long)atomic64_read(&conf->row_dread_raced),
			      (long long)atomic64_read(&conf->row_dread_declined),
			      (long long)atomic64_read(&conf->row_dread_csum_bad),
			      (long long)atomic64_read(&conf->row_rebuild_done),
			      (long long)atomic64_read(&conf->row_rebuild_declined),
			      (long long)atomic64_read(&conf->row_rebuild_csum_bad),
			      (long long)atomic64_read(&conf->row_dread_wide),
			      (long long)atomic64_read(&conf->row_rebuild_band_nomem),
			      (long long)atomic64_read(&conf->row_rebuild_stripe_chunks),
			      READ_ONCE(conf->row_rb_nwk),
			      READ_ONCE(conf->row_rb_page_bufs),
			      (long long)atomic64_read(&conf->row_rebuild_unclaimed),
			      (long long)div_u64(atomic64_read(&conf->row_rebuild_head_wait_ns),
						 NSEC_PER_MSEC),
			      (long long)atomic64_read(&conf->row_rebuild_retries),
			      (long long)atomic64_read(&conf->row_rebuild_head_timeouts),
			      (long long)atomic64_read(&conf->delayed_parked),
			      (long long)atomic64_read(&conf->delayed_aged),
			      (long long)atomic64_read(&conf->sync_token_regrant),
			      (long long)atomic64_read(&conf->overlap_slow),
			      (long long)atomic64_read(&conf->row_write_done),
			      (long long)atomic64_read(&conf->row_write_busy),
			      (long long)atomic64_read(&conf->row_write_nobuf),
			      (long long)atomic64_read(&conf->row_write_declined),
			      (long long)atomic64_read(&conf->row_write_errors),
			      (long long)atomic64_read(&conf->row_sync_done),
			      (long long)atomic64_read(&conf->row_sync_declined),
			      (long long)atomic64_read(&conf->row_sync_csum_bad),
			      (long long)atomic64_read(&conf->row_sync_stripe_chunks),
			      (long long)atomic64_read(&conf->row_sync_mismatch_blocks),
			      (long long)atomic64_read(&conf->row_sync_parity_writes),
			      (long long)atomic64_read(&conf->row_write_degraded));
	spin_unlock(&mddev->lock);
	return ret;
}

static struct md_sysfs_entry
raidkm_row_stats_entry = __ATTR(rk_row_stats, S_IRUGO,
				raidkm_row_stats_show, NULL);

static ssize_t
raidkm_bio_sort_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->batch_bio_dispatch));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_bio_sort_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	unsigned long v;
	int err;

	if (kstrtoul(page, 10, &v) || v > RK_BIO_SORT_SYNC)
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		/* A stripe in flight may have sampled the old value; both
		 * paths issue the same bios, so a mixed window is harmless. */
		WRITE_ONCE(conf->batch_bio_dispatch, v);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_bio_sort_entry = __ATTR(rk_bio_sort, S_IRUGO | S_IWUSR,
			       raidkm_bio_sort_show, raidkm_bio_sort_store);

static ssize_t
raidkm_batch_flush_show(struct mddev *mddev, char *page)
{
	struct r5conf *conf;
	int ret = 0;

	spin_lock(&mddev->lock);
	conf = mddev->private;
	if (conf)
		ret = sprintf(page, "%d\n", READ_ONCE(conf->batch_flush));
	spin_unlock(&mddev->lock);
	return ret;
}

static ssize_t
raidkm_batch_flush_store(struct mddev *mddev, const char *page, size_t len)
{
	struct r5conf *conf;
	bool v;
	int err;

	if (kstrtobool(page, &v))
		return -EINVAL;
	err = mddev_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf)
		err = -ENODEV;
	else
		/* only when bios are sent changes: any value is safe at
		 * any time */
		WRITE_ONCE(conf->batch_flush, v);
	mddev_unlock(mddev);
	return err ?: len;
}

static struct md_sysfs_entry
raidkm_batch_flush_entry = __ATTR(rk_batch_flush, S_IRUGO | S_IWUSR,
				  raidkm_batch_flush_show,
				  raidkm_batch_flush_store);

static struct attribute *raid5_attrs[] =  {
	&raid5_stripecache_size.attr,
	&raid5_stripecache_active.attr,
	&raid5_healed_blocks.attr,
	&raid5_preread_bypass_threshold.attr,
	&raid5_group_thread_cnt.attr,
	&raid5_worker_thread_cnt.attr,
	&raid5_skip_copy.attr,
	&raidkm_row_dread_entry.attr,
	&raidkm_lost_entry.attr,
	&raidkm_lost_list_entry.attr,
	&raidkm_stash_entry.attr,
	&raidkm_stash_seed_entry.attr,
	&raidkm_row_write_entry.attr,
	&raidkm_rowmap_entry.attr,
	&raidkm_snap_entry.attr,
	&raidkm_row_write_depth_entry.attr,
	&raidkm_row_rebuild_entry.attr,
	&raidkm_row_sync_entry.attr,
	&raidkm_row_rebuild_workers_entry.attr,
	&raidkm_row_rebuild_window_entry.attr,
	&raidkm_dcl_row_rebuild_entry.attr,
	&raidkm_dcl_row_rebuild_workers_entry.attr,
	&raidkm_row_rebuild_pace_entry.attr,
	&raidkm_batch_mparity_entry.attr,
	&raidkm_row_stats_entry.attr,
	&raidkm_bio_sort_entry.attr,
	&raidkm_batch_flush_entry.attr,
	&raidkm_dcl_populate.attr,
	&raidkm_dcl_auto.attr,
	&raidkm_dcl_reshape.attr,
	&raid5_rmw_level.attr,
	&raid5_stripe_size.attr,
	&r5c_journal_mode.attr,
	&ppl_write_hint.attr,
#ifdef RAIDKM_FAULT_INJECT
	&raidkm_reshape_inject.attr,
	&raidkm_reshape_jtest.attr,
	&raidkm_reshape_maptest.attr,
	&raidkm_reshape_start.attr,
#endif
	NULL,
};
static const struct attribute_group raid5_attrs_group = {
	.name = NULL,
	.attrs = raid5_attrs,
};

static int alloc_thread_groups(struct r5conf *conf, int cnt, int *group_cnt,
			       struct r5worker_group **worker_groups)
{
	int i, j, k;
	ssize_t size;

	if (cnt == 0) {
		*group_cnt = 0;
		*worker_groups = NULL;
		return 0;
	}
	/*
	 * Size the array by the node-ID *range* (nr_node_ids), not the node
	 * *count* (num_possible_nodes()): worker_groups is indexed by
	 * cpu_to_group()==cpu_to_node(), a raw node ID, which on systems with
	 * sparse node IDs (e.g. nodes 0 and 8) exceeds the count and would walk
	 * off a count-sized array.  Each online node's workers are placed on
	 * that node; unused node-ID slots are allocated with NUMA_NO_NODE so
	 * every slot is valid for the iterate/free paths below.
	 */
	*group_cnt = nr_node_ids;
	*worker_groups = kcalloc(*group_cnt, sizeof(struct r5worker_group),
				 GFP_NOIO);
	if (!*worker_groups)
		return -ENOMEM;

	size = sizeof(struct r5worker) * cnt;
	for (i = 0; i < *group_cnt; i++) {
		struct r5worker_group *group = &(*worker_groups)[i];
		struct r5worker *workers;
		int node = node_online(i) ? i : NUMA_NO_NODE;

		workers = kzalloc_node(size, GFP_NOIO, node);
		if (!workers)
			goto out_free;

		INIT_LIST_HEAD(&group->handle_list);
		INIT_LIST_HEAD(&group->loprio_list);
		group->conf = conf;
		group->workers = workers;
		group->index = i;

		for (j = 0; j < cnt; j++) {
			struct r5worker *worker = group->workers + j;
			worker->group = group;
			INIT_WORK(&worker->work, raid5_do_work);

			for (k = 0; k < NR_STRIPE_HASH_LOCKS; k++)
				INIT_LIST_HEAD(worker->temp_inactive_list + k);
		}
	}

	return 0;

out_free:
	while (--i >= 0)
		kfree((*worker_groups)[i].workers);
	kfree(*worker_groups);
	*worker_groups = NULL;
	return -ENOMEM;
}

static void free_worker_groups(struct r5worker_group *groups, int group_cnt)
{
	int i;

	if (groups)
		for (i = 0; i < group_cnt; i++)
			kfree(groups[i].workers);
	kfree(groups);
}

static void free_thread_groups(struct r5conf *conf)
{
	free_worker_groups(conf->worker_groups, conf->group_cnt);
	conf->worker_groups = NULL;
}

static sector_t
raid5_size(struct mddev *mddev, sector_t sectors, int raid_disks)
{
	struct r5conf *conf = mddev->private;

	/* snapshots: the array is the origin, the rest of the rows is the
	 * reserve (md's array_size checks against this; reshape and resize
	 * are refused on these arrays) */
	if (conf->snap)
		return conf->snap->O * conf->snap->rs;
	if (!sectors)
		sectors = mddev->dev_sectors;
	if (!raid_disks)
		/* size is defined by the smallest of previous and new size */
		raid_disks = min(conf->raid_disks, conf->previous_raid_disks);

	sectors &= ~((sector_t)conf->chunk_sectors - 1);
	sectors &= ~((sector_t)conf->prev_chunk_sectors - 1);
	if (conf->dcl)
		/* declustered: each row (one chunk per member) carries
		 * ngroups * k data columns */
		return sectors * raidkm_row_data_cols(conf);
	if (is_raidkm(conf)) {
		/*
		 * Mid m-CHANGING reshape max_degraded is max(old_m, new_m)
		 * (buffer sizing) and mis-sizes capacity: pair the disk
		 * count with ITS OWN side's parity count instead — the
		 * capacity is k either way (k is fixed across add-parity
		 * and remove-parity; steady state prev_m == m ==
		 * max_degraded, so this is bit-identical there).
		 */
		int m = (raid_disks == conf->previous_raid_disks &&
			 conf->previous_raid_disks != conf->raid_disks) ?
			conf->prev_m : conf->m;

		return sectors * (raid_disks - m);
	}
	return sectors * (raid_disks - conf->max_degraded);
}

/*
 * raid_km redesign: stock raid456 reserves the fixed
 * CPUHP_MD_RAID5_PREPARE hotplug slot.  Two modules can't share
 * the same hotplug state, so we ask the kernel for a dynamic
 * slot (CPUHP_BP_PREPARE_DYN) and remember the assigned number.
 * Set in raid5_init below, consumed by raid5_alloc_percpu and
 * free_scratch_buffer.
 */
static enum cpuhp_state raid_km_cpuhp_state;

static void free_scratch_buffer(struct r5conf *conf, struct raid5_percpu *percpu)
{
	safe_put_page(percpu->spare_page);
	percpu->spare_page = NULL;
	kvfree(percpu->scribble);
	percpu->scribble = NULL;
	kvfree(percpu->km_decode);
	percpu->km_decode = NULL;
}

static int alloc_scratch_buffer(struct r5conf *conf, struct raid5_percpu *percpu)
{
	if (conf->effective_level == 6 && !percpu->spare_page) {
		percpu->spare_page = alloc_page(GFP_KERNEL);
		if (!percpu->spare_page)
			return -ENOMEM;
	}

	if (!percpu->km_decode) {
		percpu->km_decode = kvmalloc(sizeof(struct raidkm_decode_scratch),
					     GFP_KERNEL);
		if (!percpu->km_decode)
			return -ENOMEM;
	}

	if (scribble_alloc(percpu,
			   max(conf->raid_disks,
			       conf->previous_raid_disks),
			   max(conf->chunk_sectors,
			       conf->prev_chunk_sectors)
			   / RAID5_STRIPE_SECTORS(conf))) {
		free_scratch_buffer(conf, percpu);
		return -ENOMEM;
	}

	local_lock_init(&percpu->lock);
	return 0;
}

static int raid456_cpu_dead(unsigned int cpu, struct hlist_node *node)
{
	struct r5conf *conf = hlist_entry_safe(node, struct r5conf, node);

	free_scratch_buffer(conf, per_cpu_ptr(conf->percpu, cpu));
	return 0;
}

static void raid5_free_percpu(struct r5conf *conf)
{
	if (!conf->percpu)
		return;

	cpuhp_state_remove_instance(raid_km_cpuhp_state, &conf->node);
	free_percpu(conf->percpu);
}

/*
 * raid_km redesign: build the (k+m) x k EC generator matrix and the m*k*32
 * GFNI- and base-format encode tables for the given m and k into freshly
 * kmalloc'd buffers.  Factored out of setup_conf so create, reshape-start
 * (new k) and mid-reshape assembly (previous k) share identical logic.  Matrix
 * type by m mirrors the original: Vandermonde (raid6-equivalent at m=2, MDS at
 * small k+m) for m <= RAIDKM_VANDERMONDE_MAX_M, Cauchy (always MDS) for larger
 * m.  m is invariant across a reshape, so only the dimensions change.  On
 * failure nothing is allocated (all-or-nothing).
 */
static int raidkm_build_ec(int m, int k, gfp_t gfp,
			   unsigned char **a_out,
			   unsigned char **gg_out,
			   unsigned char **gb_out)
{
	int total = k + m;
	unsigned char *a, *gg, *gb;

	a  = kmalloc_array(total, k, gfp);
	gg = kmalloc_array(m * k, 32, gfp);
	gb = kmalloc_array(m * k, 32, gfp);
	if (!a || !gg || !gb) {
		kfree(a);
		kfree(gg);
		kfree(gb);
		return -ENOMEM;
	}
	if (m <= RAIDKM_VANDERMONDE_MAX_M)
		gf_gen_rs_matrix(a, total, k);
	else
		gf_gen_cauchy1_matrix(a, total, k);
	/* skip the leading k x k identity; encode rows start at row k */
	ec_init_tables_gfni(k, m, a + k * k, gg);
	ec_init_tables_base(k, m, a + k * k, gb);
	*a_out = a;
	*gg_out = gg;
	*gb_out = gb;
	return 0;
}

static void free_conf(struct r5conf *conf)
{
	int i;

	log_exit(conf);
	raidkm_snap_free(conf);
	raidkm_stash_free(conf);
	raidkm_lost_free(conf);
	raidkm_rowmap_free(conf);
	raidkm_row_rb_set_free(conf);
	/* an abort in setup_conf() can come here before the pool exists */
	if (conf->row_wctx_free.next) {
		raidkm_row_wctx_free_idle(conf);
		WARN_ON_ONCE(conf->row_wctx_nr);	/* a row still in flight */
	}
	kvfree(conf->row_wlock);
	mempool_destroy(conf->ctx_pool);

	shrinker_free(conf->shrinker);
	free_thread_groups(conf);
	shrink_stripes(conf);
	raid5_free_percpu(conf);
	/* Before kfree(conf->disks): destroying the csum workqueues EXECUTES any
	 * still-queued work, and the workers dereference conf->disks[m].rdev
	 * for region I/O. */
	raidkm_csum_cache_free(conf);
	raidkm_dcl_free(conf);
	for (i = 0; i < conf->pool_size; i++)
		if (conf->disks[i].extra_page)
			put_page(conf->disks[i].extra_page);
	kfree(conf->disks);
	bioset_exit(&conf->bio_split);
	kfree(conf->stripe_hashtbl);
	kfree(conf->pending_data);
	kfree(conf->row_buckets);
	kfree(conf->ec_a_matrix);
	kfree(conf->ec_g_tbls_gfni);
	kfree(conf->ec_g_tbls_base);
	kfree(conf->prev_ec_a_matrix);
	kfree(conf->prev_ec_g_tbls_gfni);
	kfree(conf->prev_ec_g_tbls_base);
	kfree(conf);
}

static int raid456_cpu_up_prepare(unsigned int cpu, struct hlist_node *node)
{
	struct r5conf *conf = hlist_entry_safe(node, struct r5conf, node);
	struct raid5_percpu *percpu = per_cpu_ptr(conf->percpu, cpu);

	if (alloc_scratch_buffer(conf, percpu)) {
		pr_warn("%s: failed memory allocation for cpu%u\n",
			__func__, cpu);
		return -ENOMEM;
	}
	return 0;
}

static int raid5_alloc_percpu(struct r5conf *conf)
{
	int err = 0;

	conf->percpu = alloc_percpu(struct raid5_percpu);
	if (!conf->percpu)
		return -ENOMEM;

	err = cpuhp_state_add_instance(raid_km_cpuhp_state, &conf->node);
	if (!err) {
		conf->scribble_disks = max(conf->raid_disks,
			conf->previous_raid_disks);
		conf->scribble_sectors = max(conf->chunk_sectors,
			conf->prev_chunk_sectors);
	}
	return err;
}

static unsigned long raid5_cache_scan(struct shrinker *shrink,
				      struct shrink_control *sc)
{
	struct r5conf *conf = shrink->private_data;
	unsigned long ret = SHRINK_STOP;

	if (mutex_trylock(&conf->cache_size_mutex)) {
		ret= 0;
		while (ret < sc->nr_to_scan &&
		       conf->max_nr_stripes > conf->min_nr_stripes) {
			if (drop_one_stripe(conf) == 0) {
				ret = SHRINK_STOP;
				break;
			}
			ret++;
		}
		mutex_unlock(&conf->cache_size_mutex);
	}
	return ret;
}

static unsigned long raid5_cache_count(struct shrinker *shrink,
				       struct shrink_control *sc)
{
	struct r5conf *conf = shrink->private_data;
	unsigned int max_stripes = READ_ONCE(conf->max_nr_stripes);
	unsigned int min_stripes = READ_ONCE(conf->min_nr_stripes);

	if (max_stripes < min_stripes)
		/* unlikely, but not impossible */
		return 0;
	return max_stripes - min_stripes;
}

static struct r5conf *setup_conf(struct mddev *mddev)
{
	struct r5conf *conf;
	int raid_disk, memory, max_disks;
	struct md_rdev *rdev;
	struct disk_info *disk;
	char pers_name[16];
	int i;
	int group_cnt;
	struct r5worker_group *new_group;
	int ret = -ENOMEM;
	int scs, rwd;

	if (mddev->new_level != 5
	    && mddev->new_level != 4
	    && mddev->new_level != 6
	    && mddev->new_level != RAID_KM_LEVEL) {
		pr_warn("md/raid:%s: raid level not set to 4/5/6/%d (%d)\n",
			mdname(mddev), RAID_KM_LEVEL, mddev->new_level);
		return ERR_PTR(-EIO);
	}
	/*
	 * raidkm: for level 71, mddev->new_layout is NOT an ALGORITHM_*
	 * selector.  Its low byte carries the parity count m and bit
	 * RAIDKM_LAYOUT_ROTATING selects the parity placement (clear =
	 * PARITY_N, set = rotating; see raid_km.h).  All m in
	 * [2, RAIDKM_MAX_M] dispatch through ISA-L's ec_encode_data;
	 * users who want raid6's specific P+Q math should pick level 6.
	 * Reject an m out of range, or any unknown layout bit, before the
	 * rest of setup so the error message is clear.
	 */
	if (mddev->new_level == RAID_KM_LEVEL) {
		int rkm_m = raidkm_layout_m(mddev->new_layout);
		int rkm_known = RAIDKM_LAYOUT_KNOWN |
			(raidkm_layout_is_dcl(mddev->new_layout) ?
			 (RAIDKM_LAYOUT_DCL | RAIDKM_LAYOUT_DCL_FIELDS) : 0);

		if (mddev->new_layout & ~rkm_known) {
			pr_warn("md/raid:%s: raidkm layout 0x%x has unknown bits (known mask 0x%x)\n",
				mdname(mddev), mddev->new_layout,
				rkm_known);
			return ERR_PTR(-EINVAL);
		}
		if ((mddev->new_layout & RAIDKM_LAYOUT_STASH_META) &&
		    !(mddev->new_layout & RAIDKM_LAYOUT_STASH)) {
			pr_warn("md/raid:%s: raidkm layout 0x%x: stash-meta without the stash\n",
				mdname(mddev), mddev->new_layout);
			return ERR_PTR(-EINVAL);
		}
		/*
		 * Declustered parity (Phase 1b): the geometry is recognized and
		 * validated so mdadm/--examine round-trips cleanly, but the
		 * declustered I/O path (slot->disk indirection, (sector, group)
		 * stripe identity, distributed-spare rebuild) is not implemented
		 * yet — refuse activation rather than misinterpret the layout.
		 * Older raidkm modules reject the DCL bit outright via the
		 * unknown-bits check above, so a declustered array can never be
		 * activated by a kernel that would misread it.
		 */
		if (raidkm_layout_is_dcl(mddev->new_layout)) {
			int dcl_g = RAIDKM_LAYOUT_DCL_G(mddev->new_layout);
			int dcl_s = RAIDKM_LAYOUT_DCL_S(mddev->new_layout);
			int pool = mddev->raid_disks;

			if (dcl_g <= rkm_m || dcl_s < 1 || pool < dcl_g + dcl_s ||
			    (pool - dcl_s) % dcl_g) {
				pr_warn("md/raid:%s: invalid declustered geometry: pool %d, g=%d, m=%d, s=%d (need k>=1, s>=1, (N-s)%%g==0)\n",
					mdname(mddev), pool, dcl_g, rkm_m, dcl_s);
				return ERR_PTR(-EINVAL);
			}
			/* geometry OK; the rkdcl metadata block is loaded and
			 * verified later in setup_conf (raidkm_dcl_load, once
			 * the rdevs are attached). */
		}
		if (rkm_m < 2 || rkm_m > RAIDKM_MAX_M) {
			pr_warn("md/raid:%s: raidkm m=%d out of range [2..%d]\n",
				mdname(mddev), rkm_m, RAIDKM_MAX_M);
			return ERR_PTR(-EINVAL);
		}
		/*
		 * Enforce the geometry bound at create AND assemble: k >= 1 and
		 * k + m <= RAIDKM_MAX_STRIPE_DISKS (the GF(2^8) field limit).
		 * raid_disks == k + m, so the single comparison covers k + m, and
		 * raid_disks - m >= 1 rejects an all-parity geometry.  Without this
		 * an out-of-spec array would size past the EC matrices and the
		 * per-cpu scratch.  previous_raid_disks <= raid_disks for a grow,
		 * so this also bounds the reshape target.
		 */
		if (mddev->raid_disks > RAIDKM_MAX_STRIPE_DISKS ||
		    mddev->raid_disks - rkm_m < 1) {
			pr_warn("md/raid:%s: invalid raidkm geometry: %d disks, m=%d (need k>=1, k+m<=%d)\n",
				mdname(mddev), mddev->raid_disks, rkm_m,
				RAIDKM_MAX_STRIPE_DISKS);
			return ERR_PTR(-EINVAL);
		}
	} else if ((mddev->new_level == 5
	     && !algorithm_valid_raid5(mddev->new_layout)) ||
	    (mddev->new_level == 6
	     && !algorithm_valid_raid6(mddev->new_layout))) {
		pr_warn("md/raid:%s: layout %d not supported\n",
			mdname(mddev), mddev->new_layout);
		return ERR_PTR(-EIO);
	}
	if (is_raid6_math(mddev->new_level) && mddev->raid_disks < 4) {
		pr_warn("md/raid:%s: not enough configured devices (%d, minimum 4)\n",
			mdname(mddev), mddev->raid_disks);
		return ERR_PTR(-EINVAL);
	}

	if (!mddev->new_chunk_sectors ||
	    (mddev->new_chunk_sectors << 9) % PAGE_SIZE ||
	    !is_power_of_2(mddev->new_chunk_sectors)) {
		pr_warn("md/raid:%s: invalid chunk size %d\n",
			mdname(mddev), mddev->new_chunk_sectors << 9);
		return ERR_PTR(-EINVAL);
	}

	conf = kzalloc(sizeof(struct r5conf), GFP_KERNEL);
	if (conf == NULL)
		goto abort;

#if PAGE_SIZE != DEFAULT_STRIPE_SIZE
	conf->stripe_size = DEFAULT_STRIPE_SIZE;
	conf->stripe_shift = ilog2(DEFAULT_STRIPE_SIZE) - 9;
	conf->stripe_sectors = DEFAULT_STRIPE_SIZE >> 9;
#endif
	INIT_LIST_HEAD(&conf->free_list);
	INIT_LIST_HEAD(&conf->pending_list);
	conf->pending_data = kcalloc(PENDING_IO_MAX,
				     sizeof(struct r5pending_data),
				     GFP_KERNEL);
	if (!conf->pending_data)
		goto abort;
	for (i = 0; i < PENDING_IO_MAX; i++)
		list_add(&conf->pending_data[i].sibling, &conf->free_list);
	conf->row_buckets = kcalloc(RAIDKM_ROW_BUCKETS,
				    sizeof(*conf->row_buckets), GFP_KERNEL);
	if (!conf->row_buckets)
		goto abort;
	conf->row_dread = default_row_dread;
	conf->row_write = default_row_write;
	conf->row_wlock = kvcalloc(RAIDKM_ROW_WLOCK_SLOTS,
				   sizeof(*conf->row_wlock), GFP_KERNEL);
	if (!conf->row_wlock)
		goto abort;
	atomic_set(&conf->row_writes, 0);
	init_waitqueue_head(&conf->row_write_wait);
	spin_lock_init(&conf->row_wctx_lock);
	INIT_LIST_HEAD(&conf->row_wctx_free);
	conf->row_rebuild = default_row_rebuild;
	conf->row_sync = default_row_sync;
	conf->row_rb_workers = RK_ROW_REBUILD_WORKERS;
	conf->dcl_row_rb_workers = RK_DCL_ROW_REBUILD_WORKERS;
	conf->row_rb_window = default_row_rebuild_window < 0 ?
		RK_ROW_REBUILD_WINDOW :
		min(default_row_rebuild_window, RK_ROW_REBUILD_WINDOW_MAX);
	conf->row_rb_pace = 0;
	conf->dcl_row_rebuild = default_dcl_row_rebuild;
	conf->batch_mparity = default_batch_mparity;
	/*
	 * Multi-threaded handle_stripe via worker groups. Stock kernel ships
	 * disabled (cnt=0), but a probe on raid6 over tmpfs loops showed +43%
	 * write throughput at cnt=2 because the single raid5d kthread otherwise
	 * caps at ~75% of one core. Auto-default targets TOTAL worker threads
	 * ~= nproc/2 regardless of NUMA topology.  alloc_thread_groups() creates
	 * nr_node_ids groups, but stripes are only queued to the group of a CPU's
	 * node (worker_groups[cpu_to_node()]), so a node ID that is a hole in a
	 * sparse possible map ("0,8": 9 groups, 2 nodes) has a group that never
	 * works: divide nproc/2 by the possible nodes, not the group count, for a
	 * schedulable total of ~nproc/2.  (worker_thread_cnt's store divides by
	 * the group count instead: it inverts its show.) Floor of 2 per
	 * group preserves the win on small hosts; users can override via the
	 * default_group_thread_cnt module parameter (per group) or per-array
	 * sysfs: worker_thread_cnt (total, recommended) or group_thread_cnt
	 * (per group, stock-mdraid compatible).
	 */
	{
		int wcnt = default_group_thread_cnt;
		unsigned int nodes = num_possible_nodes();	/* see above */

		if (wcnt < 0)
			wcnt = max(num_online_cpus() / (2u * nodes), 2u);
		if (!alloc_thread_groups(conf, wcnt, &group_cnt, &new_group)) {
			conf->group_cnt = group_cnt;
			conf->worker_cnt_per_group = wcnt;
			conf->worker_groups = new_group;
		} else
			goto abort;
	}
	spin_lock_init(&conf->device_lock);
	seqcount_spinlock_init(&conf->gen_lock, &conf->device_lock);
	mutex_init(&conf->cache_size_mutex);

	init_waitqueue_head(&conf->wait_for_quiescent);
	init_waitqueue_head(&conf->wait_for_stripe);
	init_waitqueue_head(&conf->wait_for_reshape);
	INIT_LIST_HEAD(&conf->handle_list);
	INIT_LIST_HEAD(&conf->loprio_list);
	INIT_LIST_HEAD(&conf->hold_list);
	INIT_LIST_HEAD(&conf->delayed_list);
	INIT_LIST_HEAD(&conf->bitmap_list);
	init_llist_head(&conf->released_stripes);
	atomic_set(&conf->active_stripes, 0);
	atomic_set(&conf->preread_active_stripes, 0);
	atomic_set(&conf->active_aligned_reads, 0);
	spin_lock_init(&conf->pending_bios_lock);
	/*
	 * Collecting a handled stripe's member bios and submitting them in
	 * stripe-sector order costs a lock and a list_sort per flush; upstream
	 * pays that only on rotational members, where it saves seeks, and turns
	 * it off as soon as one member is non-rotational.
	 *
	 * On flash the trade is not seek time, it is REQUEST SIZE: with worker
	 * groups, several workers submit 4 KiB member I/O for different stripes
	 * at once, the block layer sees each member's sectors out of order and
	 * merges almost nothing, and a rebuild reaches the drive in ~6 KiB
	 * requests -- below the indirection unit of a large-IU SSD, which then
	 * rewrites a whole unit per request.  Single-threaded (group_thread_cnt
	 * 0) the same rebuild merges to ~125 KiB, which is what identifies
	 * ORDER, not the 4 KiB stripe unit, as the cause.
	 *
	 * So keep upstream's default and expose the choice: sysfs rk_bio_sort.
	 */
	conf->batch_bio_dispatch = RK_BIO_SORT_WRITES;
	rdev_for_each(rdev, mddev) {
		if (test_bit(Journal, &rdev->flags))
			continue;
		if (bdev_nonrot(rdev->bdev)) {
			conf->batch_bio_dispatch = RK_BIO_SORT_OFF;
			break;
		}
	}
	if (default_bio_sort >= 0)
		conf->batch_bio_dispatch = min(default_bio_sort,
					       RK_BIO_SORT_SYNC);
	/* rk_batch_flush: on flash; a longer plug merges more on disks.
	 * Chosen when the array starts, from its active members (a spare,
	 * a failed member or the journal does not count); a member added
	 * later does not change it -- set rk_batch_flush by hand then */
	conf->batch_flush = true;
	rdev_for_each(rdev, mddev) {
		if (test_bit(Journal, &rdev->flags) ||
		    test_bit(Faulty, &rdev->flags) || rdev->raid_disk < 0 ||
		    !rdev->bdev)
			continue;
		if (!bdev_nonrot(rdev->bdev)) {
			conf->batch_flush = false;
			break;
		}
	}
	if (default_batch_flush >= 0)
		conf->batch_flush = default_batch_flush > 0;

	conf->bypass_threshold = BYPASS_THRESHOLD;
	raidkm_recovery_disabled_init(conf, mddev);

	conf->raid_disks = mddev->raid_disks;
	if (mddev->reshape_position == MaxSector)
		conf->previous_raid_disks = mddev->raid_disks;
	else
		conf->previous_raid_disks = mddev->raid_disks - mddev->delta_disks;
	max_disks = max(conf->raid_disks, conf->previous_raid_disks);

	conf->disks = kcalloc(max_disks, sizeof(struct disk_info),
			      GFP_KERNEL);

	if (!conf->disks)
		goto abort;

	for (i = 0; i < max_disks; i++) {
		conf->disks[i].extra_page = alloc_page(GFP_KERNEL);
		if (!conf->disks[i].extra_page)
			goto abort;
	}

	ret = bioset_init(&conf->bio_split, BIO_POOL_SIZE, 0, 0);
	if (ret)
		goto abort;
	conf->mddev = mddev;

	ret = -ENOMEM;
	conf->stripe_hashtbl = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (!conf->stripe_hashtbl)
		goto abort;

	/* We init hash_locks[0] separately to that it can be used
	 * as the reference lock in the spin_lock_nest_lock() call
	 * in lock_all_device_hash_locks_irq in order to convince
	 * lockdep that we know what we are doing.
	 */
	spin_lock_init(conf->hash_locks);
	for (i = 1; i < NR_STRIPE_HASH_LOCKS; i++)
		spin_lock_init(conf->hash_locks + i);

	for (i = 0; i < NR_STRIPE_HASH_LOCKS; i++)
		INIT_LIST_HEAD(conf->inactive_list + i);

	for (i = 0; i < NR_STRIPE_HASH_LOCKS; i++)
		INIT_LIST_HEAD(conf->temp_inactive_list + i);

	atomic_set(&conf->r5c_cached_full_stripes, 0);
	INIT_LIST_HEAD(&conf->r5c_full_stripe_list);
	atomic_set(&conf->r5c_cached_partial_stripes, 0);
	INIT_LIST_HEAD(&conf->r5c_partial_stripe_list);
	atomic_set(&conf->r5c_flushing_full_stripes, 0);
	atomic_set(&conf->r5c_flushing_partial_stripes, 0);

	conf->level = mddev->new_level;
	/*
	 * raid_km redesign: effective_level must be set BEFORE
	 * raid5_alloc_percpu, because the CPUHP callback chain calls
	 * alloc_scratch_buffer which reads conf->effective_level to
	 * decide whether to allocate the per-CPU spare_page (needed
	 * for raid6-style P+Q syndrome validation in
	 * ops_run_check_pq → async_syndrome_val).  Without this,
	 * spare_page stays NULL and async_pq.c hits BUG_ON during
	 * the first resync check.  See struct r5conf for the field
	 * comment.
	 */
	conf->effective_level = is_raid6_math(conf->level) ? 6 : conf->level;
	conf->chunk_sectors = mddev->new_chunk_sectors;
	ret = raid5_alloc_percpu(conf);
	if (ret)
		goto abort;

	pr_debug("raid456: run(%s) called.\n", mdname(mddev));

	ret = -EIO;
	rdev_for_each(rdev, mddev) {
		raid_disk = rdev->raid_disk;
		if (raid_disk >= max_disks
		    || raid_disk < 0 || test_bit(Journal, &rdev->flags))
			continue;
		disk = conf->disks + raid_disk;

		if (test_bit(Replacement, &rdev->flags)) {
			if (disk->replacement)
				goto abort;
			disk->replacement = rdev;
		} else {
			if (disk->rdev)
				goto abort;
			disk->rdev = rdev;
		}

		if (test_bit(In_sync, &rdev->flags)) {
			pr_info("md/raid:%s: device %pg operational as raid disk %d\n",
				mdname(mddev), rdev->bdev, raid_disk);
		} else if (rdev->saved_raid_disk != raid_disk)
			/* Cannot rely on bitmap to complete recovery */
			conf->fullsync = 1;
	}

	conf->level = mddev->new_level;
	/* See struct r5conf comment: effective_level is what internal
	 * "raid6 math" checks should look at. */
	conf->effective_level = is_raid6_math(conf->level) ? 6 : conf->level;
	if (conf->level == RAID_KM_LEVEL) {
		conf->m = raidkm_layout_m(mddev->new_layout);
		conf->rotating = raidkm_layout_is_rotating(mddev->new_layout);
		/* Native checksum: disk-backed (SB layout bit) and/or in-core
		 * (native_csum module param).  Allocate the demand-paged region
		 * cache + its workqueue; csum_disk additionally persists via the
		 * reserved tail region (writeback on stop). */
		conf->csum_disk = raidkm_layout_has_csum(mddev->new_layout);
		if (native_csum || conf->csum_disk) {
			conf->csum = raidkm_csum_cache_alloc(conf);
			if (!conf->csum) {
				/* Fail the run rather than silently running an
				 * integrity-labelled array unprotected: writes
				 * would leave the on-disk region STALE while
				 * the SB layout bit still claims csum, and the
				 * NEXT assemble would false-mismatch (and
				 * heal-rewrite) every block written now. */
				pr_err("md/raid:%s: native csum alloc failed\n",
				       mdname(mddev));
				goto abort;
			}
		}
		/*
		 * Declustered: load + verify the rkdcl metadata block
		 * (magic/crc/geometry vs the layout word) and regenerate the
		 * permutation tables from the recorded seed — the loaded
		 * seed/perm_crc line in dmesg is pinned against mdadm and the
		 * reference simulator by the create gate.  A failed load is
		 * the only thing that refuses activation here; the declustered
		 * I/O path (slot->disk indirection, (sector, group) stripe
		 * identity) is complete.
		 */
		if (raidkm_layout_is_dcl(mddev->new_layout)) {
			if (raidkm_dcl_load(conf, mddev))
				goto abort;
			INIT_WORK(&conf->dcl_rescue_work,
				  raidkm_dcl_rescue_worker);
			mutex_init(&conf->dcl_retire_mutex);
			/*
			 * Write-intent bitmap: SUPPORTED (internal).  The
			 * write tracking (md core over the member rows
			 * raidkm_bitmap_sector maps a write to, or the stripe
			 * path's own count on sh->sector) and the sync
			 * skip/gate calls in raid5_sync_request both use the
			 * per-device stripe-sector domain, which is exactly
			 * the domain the declustered row iteration uses — one
			 * row's ngroups group-stripes share sh->sector, and
			 * the bitmap's per-chunk counter absorbs the multiple
			 * writers.  Spare population / copy-from-spare stay
			 * mark-journaled via the rkdcl block, independent of
			 * the bitmap.  File-backed bitmaps are untested with
			 * the dcl path — keep refusing those.
			 */
			if (mddev->bitmap_info.file) {
				pr_err("md/raid:%s: declustered + file-backed bitmap not supported\n",
				       mdname(mddev));
				goto abort;
			}
			/* Native checksum + declustered is supported: CRCs are
			 * keyed by (PHYSICAL pool disk, device block) — the
			 * write map keys stores, the read map keys verifies —
			 * and the CRC region sits one chunk past dev_sectors,
			 * after the rkdcl reserve (see raidkm_csum_region).
			 * Pre-support dcl modules refuse this combination
			 * here; pre-dcl modules reject the DCL layout bit —
			 * both fail closed. */
		}
	} else if (conf->effective_level == 6) {
		conf->m = 2;
	} else {
		conf->m = 1;
	}
	/*
	 * prev_m tracks the not-yet-reshaped geometry's parity count; it only
	 * differs from m during an add-parity reshape (wired in start_reshape).
	 * At create/assemble there is no m-change in flight, so hold it == m.
	 */
	conf->prev_m = conf->m;
	if (conf->effective_level == 6) {
		conf->max_degraded = conf->m;
		if (is_raidkm(conf))
			/* raidkm incremental-parity path: m > 2 uses ISA-L's
			 * ec_encode_data_update_*_gfni; m == 2 uses the stock
			 * raid6_call (async_gen_syndrome) RMW dance, which is
			 * byte-identical (see ops_run_prexor6 /
			 * ops_run_reconstruct6 SYNDROME_SRC_WRITTEN branches).
			 * Always advertise RMW either way so small writes skip
			 * the full-stripe RCW encode. */
			conf->rmw_level = PARITY_ENABLE_RMW;
		else if (raid6_call.xor_syndrome)
			conf->rmw_level = PARITY_ENABLE_RMW;
		else
			conf->rmw_level = PARITY_DISABLE_RMW;
	} else {
		conf->max_degraded = 1;
		conf->rmw_level = PARITY_ENABLE_RMW;
	}
	/*
	 * raidkm I/O path: ISA-L ec_encode_data_*_gfni for all m
	 * (level 6 still uses raid6_call P+Q math; level 71 unifies
	 * on generic k+m EC regardless of m).  Build the (k + m) x k
	 * generator matrix and the m * k * 32 encoding tables once
	 * at create-time and keep them alive for the array's lifetime.
	 */
	if (is_raidkm(conf)) {
		/*
		 * Declustered: stripes are g wide (k = g - m), NOT pool wide.
		 * The pool-k tables would be sliced at the wrong stride by
		 * every kk = sh->disks - m consumer — self-consistent for
		 * encode+scrub (both sides use the same slice, mismatch_cnt
		 * stays 0) but fatally wrong for the DECODE: the survivor
		 * matrix rows come out of place and gf_invert_matrix sees a
		 * singular (or worse, wrong-but-invertible) system.  Found by
		 * the Phase-2 degraded gate's reconstruct-read oracle.
		 */
		int k = conf->dcl ? (int)conf->dcl->k
				  : conf->raid_disks - conf->m;

		/* Build the current-geometry EC matrix + GFNI/base tables. */
		if (raidkm_build_ec(conf->m, k, GFP_KERNEL,
				    &conf->ec_a_matrix, &conf->ec_g_tbls_gfni,
				    &conf->ec_g_tbls_base)) {
			ret = -ENOMEM;
			goto abort;
		}
		/*
		 * Assembling an array that is mid-reshape (reshape_position set,
		 * a real disk-count change): the not-yet-reshaped region still
		 * uses the previous geometry, so build its tables too.  They are
		 * selected per stripe by region (raidkm_a_matrix/raidkm_g_*) and
		 * freed when the reshape finishes (raid5_finish_reshape).  For an
		 * add-parity reshape the previous geometry's parity count differs
		 * from conf->m and is carried by mddev->layout (the pre-reshape
		 * layout); for grow-data it equals conf->m.  prev_m must reflect
		 * that so raidkm_sh_m() picks the right m for before-region stripes.
		 */
		if (mddev->reshape_position != MaxSector &&
		    conf->previous_raid_disks != conf->raid_disks) {
			int prev_m = raidkm_layout_m(mddev->layout);
			int pk = conf->previous_raid_disks - prev_m;

			conf->prev_m = prev_m;
			if (raidkm_build_ec(prev_m, pk, GFP_KERNEL,
					    &conf->prev_ec_a_matrix,
					    &conf->prev_ec_g_tbls_gfni,
					    &conf->prev_ec_g_tbls_base)) {
				ret = -ENOMEM;
				goto abort;
			}
			/* max_degraded was set from conf->m above; mid
			 * m-change the stripe buffers must fit the LARGER
			 * side (remove-parity: the old, wider one).  Failure
			 * acceptance keys on the smaller side in has_failed. */
			conf->max_degraded = max_t(int, conf->prev_m, conf->m);
		}
	}
	conf->algorithm = mddev->new_layout;
	conf->reshape_progress = mddev->reshape_position;
	if (conf->reshape_progress != MaxSector) {
		conf->prev_chunk_sectors = mddev->chunk_sectors;
		conf->prev_algo = mddev->layout;
	} else {
		conf->prev_chunk_sectors = conf->chunk_sectors;
		conf->prev_algo = conf->algorithm;
	}

	/* The 0644 module parameters can change under us: read each once,
	 * so a concurrent write cannot pass one test and fail the next. */
	scs = READ_ONCE(default_stripe_cache_size);
	rwd = READ_ONCE(default_row_write_depth);
	conf->min_nr_stripes = NR_STRIPES;
	if (scs > 0) {
		/* the same bounds raid_km_set_cache_size() accepts */
		conf->min_nr_stripes = clamp(scs, 17, RAID5_MAX_NR_STRIPES);
	} else if (scs < 0) {
		int per_stripe_kb = (sizeof(struct stripe_head) +
			max_disks * (sizeof(struct bio) + PAGE_SIZE)) / 1024;

		conf->min_nr_stripes = clamp(RAIDKM_STRIPE_CACHE_BUDGET_KB /
					     max(per_stripe_kb, 1),
					     NR_STRIPES, RAIDKM_STRIPE_CACHE_START);
	}
	conf->row_write_depth_auto = rwd <= 0;
	conf->row_write_depth = conf->row_write_depth_auto ?
		raidkm_row_write_depth_auto(conf) :
		min(rwd, RK_ROW_WRITE_DEPTH_MAX);
	if (mddev->reshape_position != MaxSector) {
		int stripes = max_t(int,
			((mddev->chunk_sectors << 9) / RAID5_STRIPE_SIZE(conf)) * 4,
			((mddev->new_chunk_sectors << 9) / RAID5_STRIPE_SIZE(conf)) * 4);
		conf->min_nr_stripes = max(NR_STRIPES, stripes);
		if (conf->min_nr_stripes != NR_STRIPES)
			pr_info("md/raid:%s: force stripe size %d for reshape\n",
				mdname(mddev), conf->min_nr_stripes);
	}
	memory = conf->min_nr_stripes * (sizeof(struct stripe_head) +
		 max_disks * ((sizeof(struct bio) + PAGE_SIZE))) / 1024;
	atomic_set(&conf->empty_inactive_list_nr, NR_STRIPE_HASH_LOCKS);
	if (grow_stripes(conf, conf->min_nr_stripes)) {
		pr_warn("md/raid:%s: couldn't allocate %dkB for buffers\n",
			mdname(mddev), memory);
		ret = -ENOMEM;
		goto abort;
	} else
		pr_debug("md/raid:%s: allocated %dkB\n", mdname(mddev), memory);
	/*
	 * Losing a stripe head costs more than the time to refill it,
	 * it reduces the queue depth and so can hurt throughput.
	 * So set it rather large, scaled by number of devices.
	 */
	conf->shrinker = shrinker_alloc(0, "md-raid5:%s", mdname(mddev));
	if (!conf->shrinker) {
		ret = -ENOMEM;
		pr_warn("md/raid:%s: couldn't allocate shrinker.\n",
			mdname(mddev));
		goto abort;
	}

	conf->shrinker->seeks = DEFAULT_SEEKS * conf->raid_disks * 4;
	conf->shrinker->scan_objects = raid5_cache_scan;
	conf->shrinker->count_objects = raid5_cache_count;
	conf->shrinker->batch = 128;
	conf->shrinker->private_data = conf;

	shrinker_register(conf->shrinker);

	sprintf(pers_name, "raid%d", mddev->new_level);
	rcu_assign_pointer(conf->thread,
			   md_register_thread(raid5d, mddev, pers_name));
	if (!conf->thread) {
		pr_warn("md/raid:%s: couldn't allocate thread.\n",
			mdname(mddev));
		ret = -ENOMEM;
		goto abort;
	}

	return conf;

 abort:
	if (conf)
		free_conf(conf);
	return ERR_PTR(ret);
}

static int raidkm_only_parity(struct r5conf *conf, int raid_disk, int m,
			      int raid_disks)
{
	/*
	 * conf->algorithm is the PACKED raidkm layout (m | ROTATING bit), NOT an
	 * ALGORITHM_* value, so it must never reach only_parity()'s enum switch.
	 * A disk holds only parity iff the layout is fixed parity-last (the tail
	 * m slots); in the rotating layout every disk carries data in some
	 * stripe, so none is parity-only.
	 */
	if (conf->rotating)
		return 0;
	return raid_disk >= raid_disks - m;
}

static int only_parity(int raid_disk, int algo, int raid_disks, int max_degraded)
{
	switch (algo) {
	case ALGORITHM_PARITY_0:
		if (raid_disk < max_degraded)
			return 1;
		break;
	case ALGORITHM_PARITY_N:
		if (raid_disk >= raid_disks - max_degraded)
			return 1;
		break;
	case ALGORITHM_PARITY_0_6:
		if (raid_disk == 0 ||
		    raid_disk == raid_disks - 1)
			return 1;
		break;
	case ALGORITHM_LEFT_ASYMMETRIC_6:
	case ALGORITHM_RIGHT_ASYMMETRIC_6:
	case ALGORITHM_LEFT_SYMMETRIC_6:
	case ALGORITHM_RIGHT_SYMMETRIC_6:
		if (raid_disk == raid_disks - 1)
			return 1;
	}
	return 0;
}

/* Data cells in one full stripe row — the io_opt / full-stripe-write unit.
 * On a declustered array a row is the k data cells of one g-wide group;
 * raid_disks is the pool width N (every group plus the distributed
 * spares), so raid_disks - max_degraded is not the width of anything a
 * single write can span.  Reported to the block layer as optimal_io_size,
 * which mke2fs & co. turn into fs stride/stripe_width.  raid_disks - m, not
 * - max_degraded: across a parity change that is max(prev_m, m) until
 * raid5_finish_reshape() collapses it, one short of k after a remove-parity,
 * and io_opt, the bio cap's floor and the row boundary must agree.
 */
static int raid5_stripe_data_disks(struct r5conf *conf)
{
	if (conf->dcl)
		return conf->dcl->k;
	return conf->raid_disks - conf->m;
}

/*
 * The per-request context of raid5_make_request(), from a pool: its stripe
 * bitmap has one bit per stripe of the largest bio the array takes, which
 * raid5_set_limits() raises to a whole row when a row is over
 * RAID5_MAX_REQ_STRIPES stripes (as upstream 4ffe28ed0d7c "md/raid5: make
 * sure max_sectors is not less than io_opt" does, with this pool).  The limit
 * is set once, before this runs, and a reshape only moves io_opt.  dm-raid
 * has no queue of ours: it keeps the old fixed size.
 */
#define RAID5_CTX_POOL_MIN	16

static int raid5_create_ctx_pool(struct r5conf *conf)
{
	struct stripe_request_ctx *ctx;
	unsigned int stripes = RAID5_MAX_REQ_STRIPES;

	if (!mddev_is_dm(conf->mddev))
		stripes = max_t(unsigned int, stripes,
				queue_max_hw_sectors(conf->mddev->gendisk->queue) >>
				RAID5_STRIPE_SHIFT(conf));
	/* + 1: an unaligned bio spans one more stripe */
	conf->ctx_size = struct_size(ctx, sectors_to_do,
				     BITS_TO_LONGS(stripes + 1));
	conf->ctx_pool = mempool_create_kmalloc_pool(RAID5_CTX_POOL_MIN,
						     conf->ctx_size);
	return conf->ctx_pool ? 0 : -ENOMEM;
}

/*
 * The row in sectors, the boundary bios are split at (lim.chunk_sectors).
 * From the geometry, not from lim.io_opt: stacking makes that the lcm with a
 * member's own io_opt (NVMe NOWS, dm, nested md), which is not the row.
 */
static unsigned int raidkm_row_sectors(struct r5conf *conf)
{
	/* declustered with the row map: its row, every group of a device row
	 * (raidkm_row_data_sectors()), so a write of a whole one comes as one
	 * bio -- the row map makes it W, a snapshot redirects it whole
	 * instead of a read, merge and copy.  A multiple of each group's
	 * stripe; the row write path, the other user of the boundary, is off
	 * on declustered arrays. */
	if (conf->dcl && conf->rowmap)
		return raidkm_row_data_sectors(conf);
	return conf->chunk_sectors * raid5_stripe_data_disks(conf);
}

/*
 * The row in bytes for lim.io_opt.  In 64 bits, then clamped: the
 * declustered row (chunk x ngroups x k) is ngroups times the old chunk x k
 * and a legal geometry (a 16 MiB chunk, ~250 data columns) reaches 4 GiB,
 * where a 32-bit << 9 wraps -- and max_hw_sectors and the request
 * context's stripe bitmap are derived from io_opt.  Clamped to a whole
 * number of chunks.
 */
static unsigned int raidkm_row_io_opt(struct r5conf *conf)
{
	u64 bytes = (u64)raidkm_row_sectors(conf) << 9;
	unsigned int cb = conf->chunk_sectors << 9;

	if (bytes <= UINT_MAX)
		return bytes;
	return rounddown(UINT_MAX, cb);
}

/*
 * The largest bio the block layer will send us: what blk_validate_limits()
 * makes max_sectors of -- max_hw_sectors, a member's transfer limit stacked
 * in as max_dev_sectors, and the user's max_sectors_kb, the smallest set.
 * Taken when the limits are set and when a reshape ends: a max_sectors_kb
 * written on the array later is not followed (the queue has no hook for
 * us), and a value below the row then gets bios cut at both.
 */
static unsigned int raidkm_bio_cap(const struct queue_limits *lim)
{
	unsigned int cap = lim->max_hw_sectors;

	if (lim->max_dev_sectors)
		cap = min(cap, lim->max_dev_sectors);
	if (lim->max_user_sectors)
		cap = min(cap, lim->max_user_sectors);
	return cap;
}

/*
 * A reshape moved the row: mddev_update_io_opt() with the row boundary
 * raid5_set_limits() splits bios at moved along, or bios would go on being
 * split at the old row and miss the row path.  io_min is recomputed too:
 * after a chunk-size reshape the live one is the old chunk.
 */
static void raidkm_update_row_limits(struct r5conf *conf)
{
	struct mddev *mddev = conf->mddev;
	struct queue_limits lim;

	/* the auto depth follows the new row; contexts built for the old
	 * geometry are rebuilt as they are taken (raidkm_row_wctx_get) */
	spin_lock(&conf->row_wctx_lock);
	if (conf->row_write_depth_auto)
		WRITE_ONCE(conf->row_write_depth,
			   raidkm_row_write_depth_auto(conf));
	spin_unlock(&conf->row_wctx_lock);
	raidkm_row_wctx_free_idle(conf);
	if (mddev_is_dm(mddev))
		return;
	/* as mddev_update_io_opt(): not worth it if we cannot suspend */
	if (mddev_suspend(mddev, false) < 0)
		return;
	lim = queue_limits_start_update(mddev->gendisk->queue);
	lim.io_min = conf->chunk_sectors << 9;
	lim.io_opt = raidkm_row_io_opt(conf);	/* the row */
	/*
	 * raid5_set_limits()'s rule again for the new row: a member's request
	 * cap (max_user_sectors, stacked in at run time) below a row splits
	 * every full-row write -- a cap that was at least the old row can be
	 * below a grown one.
	 */
	if (lim.max_user_sectors && (lim.max_user_sectors << 9) < lim.io_opt)
		lim.max_user_sectors = 0;
	/*
	 * No larger than the bio cap (raidkm_bio_cap()): raid5_set_limits()
	 * raises max_hw_sectors to a row only at run time (the request
	 * context's stripe bitmap is sized from it once,
	 * raid5_create_ctx_pool()), so a reshape that grows the row past it
	 * would get bios cut at both the cap and the row
	 * (2048/512/2048/512 for a 2560-sector row) -- the row path cannot
	 * take a row larger than a bio anyway until the array is restarted.
	 */
	lim.chunk_sectors = min(raidkm_row_sectors(conf), raidkm_bio_cap(&lim));
	queue_limits_commit_update(mddev->gendisk->queue, &lim);
	mddev_resume(mddev);
}

static int raid5_set_limits(struct mddev *mddev)
{
	struct r5conf *conf = mddev->private;
	struct queue_limits lim;
	int data_disks, stripe;
	struct md_rdev *rdev;

	/*
	 * The read-ahead size must cover two whole stripes, which is
	 * 2 * (datadisks) * chunksize where 'n' is the number of raid devices.
	 * Declustered: the whole-stripe unit is the k-cell group row.  During
	 * an online g-change the NEW geometry's k is used — read-ahead sizing
	 * is a performance hint, so tracking the finalize target rather than
	 * the (transient) previous geometry is fine.
	 */
	if (conf->dcl)
		data_disks = conf->dcl->k;
	else
		data_disks = conf->previous_raid_disks - conf->prev_m;

	/*
	 * We can only discard a whole stripe. It doesn't make sense to
	 * discard data disk but write parity disk.  Declustered: a discard
	 * takes whole device rows, ngroups x k chunks (make_discard_request)
	 */
	stripe = roundup_pow_of_two((conf->dcl ? conf->dcl->ngroups * conf->dcl->k :
				     data_disks) * (mddev->chunk_sectors << 9));

	md_init_stacking_limits(&lim);
#ifdef RAIDKM_MD_LBS
	/*
	 * md core keeps the logical block size in the 1.x superblock and
	 * md/logical_block_size (RHEL 10.3); 0 (an array from an older
	 * kernel) stacks as before.  Stock RHEL 10.3 raid5 sets it the same
	 * way.
	 */
	lim.logical_block_size = mddev->logical_block_size;
#endif
	/* the current chunk (conf's: the new one mid chunk-size reshape), as
	 * the row boundary below uses */
	lim.io_min = conf->chunk_sectors << 9;
	lim.io_opt = raidkm_row_io_opt(conf);	/* the row */
	lim.features |= BLK_FEAT_RAID_PARTIAL_STRIPES_EXPENSIVE;

	/*
	 * md-kmec default: enable zero-copy writes (skip_copy).  For a
	 * full-page-aligned write we alias the stripe-cache page directly to
	 * the incoming bio page instead of memcpy'ing it in via biodrain,
	 * which is the dominant non-EC cost on full-stripe writes (~+36% on a
	 * wide CPU-bound array).  The only requirement is stable pages, which
	 * is free for the O_DIRECT OST workload md-kmec targets.  Can be
	 * overridden per-array via the skip_copy sysfs attribute.
	 */
	conf->skip_copy = 1;
	lim.features |= BLK_FEAT_STABLE_WRITES;
	lim.discard_granularity = stripe;
	lim.max_write_zeroes_sectors = 0;
#ifdef RAIDKM_HAS_WZEROES_UNMAP
	/*
	 * Must match max_write_zeroes_sectors or blk_validate_limits() fails
	 * the array with a bare -EINVAL; it stacks as a min, so members that
	 * advertise unmapping write-zeroes (NVMe with DEAC) would leave it
	 * non-zero.  Stock raid5 clears it the same way.
	 */
	lim.max_hw_wzeroes_unmap_sectors = 0;
#endif
	mddev_stack_rdev_limits(mddev, &lim, 0);
	rdev_for_each(rdev, mddev)
		queue_limits_stack_bdev(&lim, rdev->bdev, rdev->new_data_offset,
				mddev->gendisk->disk_name);
	/*
	 * No REQ_NOWAIT (upstream 3fe5b7c9, "md: remove REQ_NOWAIT support
	 * from raid1/10/456", 7.2; the builtin md core still sets the feature
	 * in md_init_stacking_limits()).  raidkm blocks internally anyway, and
	 * a NOWAIT bio it does take goes wrong: io_uring sends a 1 MiB O_DIRECT
	 * read as one NOWAIT bio, the aligned-read bypass clones it per chunk
	 * with the flag, a member whose max transfer is below the chunk must
	 * split its clone, the block layer refuses to split a NOWAIT bio
	 * (BLK_STS_AGAIN), and raid5_align_endio() takes that for a read error:
	 * the whole read is redone through the stripe cache on raid5d, 4 KiB at
	 * a time (fio 1 MiB io_uring reads 7x slower than 2 MiB or libaio on a
	 * 4-member RHEL 9.8 rig, 36x on 4 NVMe: the "1vs2MiB" problem).
	 * Without the feature io_uring issues the reads from a worker that may
	 * block, as it does for 2 MiB.  Stacking only clears features, so a
	 * member added later cannot set it again.
	 */
	lim.features &= ~BLK_FEAT_NOWAIT;
	/*
	 * Split bios at row boundaries (upstream d51e1668fad6, 7.1).  Without
	 * it the block layer cuts a bio over max_sectors into pieces counted
	 * from the bio's own start, so a bio that starts mid-row -- the second
	 * of two bios a 4 MiB request was submitted as -- reaches us as pieces
	 * that each straddle two rows: none goes through the row path
	 * (raidkm_row_write_bio() takes whole rows only), all through the
	 * stripe cache.  Split at rows, only the partial rows at a bio's ends
	 * take the stripe cache.  Set after the stacking above: a member's own
	 * boundary (an NVMe NOIOB, say) is in the member's sectors, not ours,
	 * and would otherwise narrow this one to a fraction of a row.  Capped
	 * at the bio cap below, once that is final.
	 */
	lim.chunk_sectors = raidkm_row_sectors(conf);

	/*
	 * Zeroing is required for discard, otherwise data could be lost.
	 *
	 * Consider a scenario: discard a stripe (the stripe could be
	 * inconsistent if discard_zeroes_data is 0); write one disk of the
	 * stripe (the stripe could be inconsistent again depending on which
	 * disks are used to calculate parity); the disk is broken; The stripe
	 * data of this disk is lost.
	 *
	 * We only allow DISCARD if the sysadmin has confirmed that only safe
	 * devices are in use by setting a module parameter.  A better idea
	 * might be to turn DISCARD into WRITE_ZEROES requests, as that is
	 * required to be safe.
	 */
	if (conf->rowmap) {
		/*
		 * With the row map a discarded row is U, so the array can
		 * always take a discard (declustered too: a row is one chunk
		 * of every member there as well).  The members get it only under the
		 * same rule as without the map (devices_handle_discard_safely):
		 * a trimmed block that does not read back the same twice
		 * breaks the parity a later reconstruct-write builds over it
		 * (U -> N), and the U goes to disk lazily, so a crash before
		 * that leaves a W row over trimmed members.
		 */
		conf->rowmap->member_discard = devices_handle_discard_safely &&
			lim.max_discard_sectors >= (stripe >> 9) &&
			lim.discard_granularity >= stripe;
		if (!conf->rowmap->member_discard) {
			lim.max_hw_discard_sectors = UINT_MAX;
			lim.discard_granularity = stripe;
		}
	} else if (!devices_handle_discard_safely ||
	    lim.max_discard_sectors < (stripe >> 9) ||
	    lim.discard_granularity < stripe)
		lim.max_hw_discard_sectors = 0;

	/*
	 * Requests require having a bitmap for each stripe.
	 * Limit the max sectors based on this.
	 */
	lim.max_hw_sectors = RAID5_MAX_REQ_STRIPES << RAID5_STRIPE_SHIFT(conf);
	if ((lim.max_hw_sectors << 9) < lim.io_opt)
		lim.max_hw_sectors = lim.io_opt >> 9;

	/*
	 * A member's *user* request cap (its queue/max_sectors_kb) stacks into
	 * ours, and some targets ship one below a full row -- 128 KiB on the
	 * NVMe-oF namespaces of at least one array we measure on.  Inheriting it
	 * splits every full-row write into partial rows, and each piece then
	 * costs a read-modify-write: on ten NVMe namespaces, 8+2 at a 128 KiB
	 * chunk, a 1 MiB sequential write reached the members as 6.0 KiB writes
	 * with 3.3M prereads and ran 32% slower, against 127.9 KiB writes and no
	 * prereads once the cap is ignored.  Dropping it here costs the member
	 * nothing: its own queue still caps the requests we send it.
	 */
	if (lim.max_user_sectors && (lim.max_user_sectors << 9) < lim.io_opt)
		lim.max_user_sectors = 0;

	/*
	 * The row boundary no larger than the bio cap, as in
	 * raidkm_update_row_limits().  max_hw_sectors is at least io_opt, the
	 * row, but the cap can still be lower: a member's transfer limit
	 * (max_dev_sectors) stacks in below it, and the stacking above zeroes
	 * io_opt when it is not a multiple of a member's physical block size,
	 * leaving max_hw_sectors at the fixed RAID5_MAX_REQ_STRIPES floor --
	 * a larger row would get bios cut at both.
	 */
	lim.chunk_sectors = min(lim.chunk_sectors, raidkm_bio_cap(&lim));

	/* No restrictions on the number of segments in the request */
	lim.max_segments = USHRT_MAX;

	return queue_limits_set(mddev->gendisk->queue, &lim);
}

/*
 * @slot was an active member when the survivors' superblocks were last
 * written, before the crash: its role is in their dev_roles.  A member that
 * failed earlier is marked faulty there, and its copy is behind every write
 * made since.  Read from the superblocks as assembled (md writes them only
 * after raid5_run).
 */
static bool raidkm_lost_was_active(struct r5conf *conf, int slot)
{
	struct md_rdev *rd;

	rdev_for_each(rd, conf->mddev) {
		struct mdp_superblock_1 *sb;
		u32 i, max;

		if (rd->raid_disk < 0 || test_bit(Faulty, &rd->flags) ||
		    !test_bit(In_sync, &rd->flags) || !rd->sb_page ||
		    conf->mddev->major_version != 1)
			continue;
		sb = page_address(rd->sb_page);
		max = min_t(u32, le32_to_cpu(sb->max_dev),
			    (PAGE_SIZE - 256) / 2);
		for (i = 0; i < max; i++)
			if (le16_to_cpu(sb->dev_roles[i]) == slot)
				return true;
		return false;	/* every survivor holds the same roles */
	}
	return false;
}

/* the dirty degraded start: a missing member that dropped out with the
 * crash has a current copy of its blocks (raidkm_lost_member_current).
 * Recorded on disk at once, so a restart before any entry keeps it.  True. */
static bool raidkm_lost_start_missing(struct r5conf *conf)
{
	bool any = false;
	int i;

	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rd = conf->disks[i].rdev;

		if ((!rd || test_bit(Faulty, &rd->flags)) &&
		    raidkm_lost_was_active(conf, i)) {
			raidkm_lost_note_missing(conf, i);
			any = true;
		}
	}
	if (any)
		raidkm_lost_save(conf);
	return true;
}

static int raid5_run(struct mddev *mddev)
{
	struct r5conf *conf;
	int dirty_parity_disks = 0;
	struct md_rdev *rdev;
	struct md_rdev *journal_dev = NULL;
	sector_t reshape_offset = 0;
	int i;
	long long min_offset_diff = 0;
	int first = 1;
	int ret = -EIO;

	if (mddev->recovery_cp != MaxSector)
		pr_notice("md/raid:%s: not clean -- starting background reconstruction\n",
			  mdname(mddev));

	rdev_for_each(rdev, mddev) {
		long long diff;

		if (test_bit(Journal, &rdev->flags)) {
			journal_dev = rdev;
			continue;
		}
		if (rdev->raid_disk < 0)
			continue;
		diff = (rdev->new_data_offset - rdev->data_offset);
		if (first) {
			min_offset_diff = diff;
			first = 0;
		} else if (mddev->reshape_backwards &&
			 diff < min_offset_diff)
			min_offset_diff = diff;
		else if (!mddev->reshape_backwards &&
			 diff > min_offset_diff)
			min_offset_diff = diff;
	}

	if ((test_bit(MD_HAS_JOURNAL, &mddev->flags) || journal_dev) &&
	    (mddev->bitmap_info.offset || mddev->bitmap_info.file)) {
		pr_notice("md/raid:%s: array cannot have both journal and bitmap\n",
			  mdname(mddev));
		return -EINVAL;
	}

#ifdef RAIDKM_MD_BITMAP_ID
	/*
	 * md core picks the bitmap type (md/bitmap_type, which mdadm sets from
	 * --bitmap=lockless) before it runs the personality.  raidkm keeps its
	 * own bitmap holds and row / declustered resync and has not been
	 * reviewed against the lockless bitmap (llbitmap), which lets stock
	 * raid5 skip the resync of regions never written.  Refuse it rather
	 * than leave parity unchecked, and any later bitmap type with it: only
	 * the classic bitmap and none are allowed.  This gate is at start only.
	 * On Ubuntu 26.04 (checked on 7.0.0-29) a running array cannot switch
	 * afterwards: md core gives a bitmap-less array the "none" ops
	 * (md/bitmap_type then returns -EBUSY), and adding a bitmap at runtime
	 * creates the classic one.  RHEL 10.3's md core does neither (a
	 * bitmap-less array keeps bitmap_ops NULL), but 10.3 does not build
	 * llbitmap, so md/bitmap_type cannot select it (-ENOENT).
	 * Not covered: on the Ubuntu 26.04 core, md_run() creates the bitmap
	 * after this, and when the on-disk bitmap superblock is llbitmap its
	 * version-mismatch fallback switches bitmap_id to it ("bitmap version
	 * mismatch").  Only a raidkm without this check could have written
	 * such a superblock, and md ignores pers->start()'s return, so there
	 * is no later point to refuse.
	 */
	if (mddev->bitmap_id != ID_BITMAP &&
	    mddev->bitmap_id != ID_BITMAP_NONE) {
		pr_warn("md/raid:%s: raidkm supports only the classic bitmap or none, not %s (bitmap id %d)\n",
			mdname(mddev),
			mddev->bitmap_id == ID_LLBITMAP ? "the lockless bitmap (llbitmap)" : "this bitmap type",
			mddev->bitmap_id);
		return -EINVAL;
	}
#endif

	if (mddev->reshape_position != MaxSector) {
		/* Check that we can continue the reshape.
		 * Difficulties arise if the stripe we would write to
		 * next is at or after the stripe we would read from next.
		 * For a reshape that changes the number of devices, this
		 * is only possible for a very short time, and mdadm makes
		 * sure that time appears to have past before assembling
		 * the array.  So we fail if that time hasn't passed.
		 * For a reshape that keeps the number of devices the same
		 * mdadm must be monitoring the reshape can keeping the
		 * critical areas read-only and backed up.  It will start
		 * the array in read-only mode, so we check for that.
		 */
		sector_t here_new, here_old;
		int old_disks;
		int max_degraded = (is_raid6_math(mddev->level) ? 2 : 1);
		/* Parity counts of the new and old geometries.  For raidkm m is
		 * packed in the layout low byte and an add-parity reshape changes
		 * it, so derive each side's count from its layout; the generic
		 * raid4/5/6 fallback (1 or 2) is the same on both sides. */
		int new_md = max_degraded, old_md = max_degraded;
		unsigned int chunk_sectors;
		int new_data_disks;

		if (mddev->level == RAID_KM_LEVEL) {
			new_md = raidkm_layout_m(mddev->new_layout);
			old_md = raidkm_layout_m(mddev->layout);
		}

		if (journal_dev) {
			pr_warn("md/raid:%s: don't support reshape with journal - aborting.\n",
				mdname(mddev));
			return -EINVAL;
		}

		if (mddev->new_level != mddev->level) {
			pr_warn("md/raid:%s: unsupported reshape required - aborting.\n",
				mdname(mddev));
			return -EINVAL;
		}
		old_disks = mddev->raid_disks - mddev->delta_disks;
		/* reshape_position must be on a new-stripe boundary, and one
		 * further up in new geometry must map after here in old
		 * geometry.
		 * If the chunk sizes are different, then as we perform reshape
		 * in units of the largest of the two, reshape_position needs
		 * be a multiple of the largest chunk size times new data disks.
		 */
		here_new = mddev->reshape_position;
		chunk_sectors = max(mddev->chunk_sectors, mddev->new_chunk_sectors);
		new_data_disks = mddev->raid_disks - new_md;
		/*
		 * Declustered: a device row carries ngroups*k data columns, not
		 * raid_disks - m, and reshape_position is frontier_row *
		 * (ngroups*k) * chunk (raidkm_reshape_dcl_cow).  Use that data
		 * count so the stripe-boundary check passes and reshape_offset
		 * resolves to the per-disk frontier (here_new == frontier_row).
		 */
		if (raidkm_layout_is_dcl(mddev->new_layout)) {
			int dg = RAIDKM_LAYOUT_DCL_G(mddev->new_layout);
			int ds = RAIDKM_LAYOUT_DCL_S(mddev->new_layout);
			int dng = (mddev->raid_disks - ds) / dg;

			new_data_disks = dng * (dg - new_md);
		}
		if (sector_div(here_new, chunk_sectors * new_data_disks)) {
			pr_warn("md/raid:%s: reshape_position not on a stripe boundary\n",
				mdname(mddev));
			return -EINVAL;
		}
		reshape_offset = here_new * chunk_sectors;
		/* here_new is the stripe we will write to */
		here_old = mddev->reshape_position;
		sector_div(here_old, chunk_sectors * (old_disks - old_md));
		/* here_old is the first stripe that we might need to read
		 * from */
		if (mddev->delta_disks == 0 &&
		    !raidkm_layout_is_dcl(mddev->new_layout)) {
			/* We cannot be sure it is safe to start an in-place
			 * reshape.  It is only safe if user-space is monitoring
			 * and taking constant backups.
			 * mdadm always starts a situation like this in
			 * readonly mode so it can take control before
			 * allowing any writes.  So just check for that.
			 * (A declustered spare-count change is also delta_disks
			 * == 0, but it is CoW-staged + journal-recoverable,
			 * so it takes the COW branch below instead of this
			 * backup-monitored classic path.)
			 */
			if (abs(min_offset_diff) >= mddev->chunk_sectors &&
			    abs(min_offset_diff) >= mddev->new_chunk_sectors)
				/* not really in-place - so OK */;
			else if (mddev->ro == 0) {
				pr_warn("md/raid:%s: in-place reshape must be started in read-only mode - aborting\n",
					mdname(mddev));
				return -EINVAL;
			}
		} else if (mddev->level == RAID_KM_LEVEL &&
			   (raidkm_layout_is_dcl(mddev->new_layout) ||
			    (mddev->delta_disks > 0 &&
			     (new_md == old_md || new_md == old_md + 1)) ||
			    (mddev->delta_disks < 0 &&
			     (new_md == old_md || new_md == old_md - 1)))) {
			/* COW reshape.  Declustered (pool-expansion / add-parity /
			 * add-data / spare-count, the last with delta_disks == 0)
			 * and classic raidkm add-parity/add-data/shrink-data/
			 * REMOVE-parity (delta < 0, m-1): the stock
			 * frontier math does not apply.  For add-parity read and
			 * write are the same sectors (here_new == here_old since
			 * the data-disk count is unchanged); for add-data / a
			 * denser dcl packing a forward migration never overwrites
			 * a not-yet-vacated source row.  Either way the per-band
			 * COW stages to scratch before overwriting home, and
			 * recovery is journal-driven (raidkm_reshape_recover) —
			 * including a resume at reshape_position 0, which the
			 * stock check would reject as "too early".  This is the
			 * normal dm/LVM activation path: the reshape is stamped
			 * into the superblocks by one table load and actually
			 * runs on the next. */
			pr_debug("md/raid:%s: raidkm COW reshape will continue\n",
				 mdname(mddev));
		} else if (mddev->reshape_backwards
		    ? (here_new * chunk_sectors + min_offset_diff <=
		       here_old * chunk_sectors)
		    : (here_new * chunk_sectors >=
		       here_old * chunk_sectors + (-min_offset_diff))) {
			/* Reading from the same stripe as writing to - bad */
			pr_warn("md/raid:%s: reshape_position too early for auto-recovery - aborting.\n",
				mdname(mddev));
			return -EINVAL;
		}
		pr_debug("md/raid:%s: reshape will continue\n", mdname(mddev));
		/* OK, we should be able to continue; */
	} else {
		BUG_ON(mddev->level != mddev->new_level);
		BUG_ON(mddev->layout != mddev->new_layout);
		BUG_ON(mddev->chunk_sectors != mddev->new_chunk_sectors);
		BUG_ON(mddev->delta_disks != 0);
	}

	if (test_bit(MD_HAS_JOURNAL, &mddev->flags) &&
	    test_bit(MD_HAS_PPL, &mddev->flags)) {
		pr_warn("md/raid:%s: using journal device and PPL not allowed - disabling PPL\n",
			mdname(mddev));
		clear_bit(MD_HAS_PPL, &mddev->flags);
		clear_bit(MD_HAS_MULTIPLE_PPLS, &mddev->flags);
	}

	if (mddev->private == NULL)
		conf = setup_conf(mddev);
	else
		conf = mddev->private;

	if (IS_ERR(conf))
		return PTR_ERR(conf);

	if (test_bit(MD_HAS_JOURNAL, &mddev->flags)) {
		if (!journal_dev) {
			pr_warn("md/raid:%s: journal disk is missing, force array readonly\n",
				mdname(mddev));
			mddev->ro = 1;
			set_disk_ro(mddev->gendisk, 1);
		} else if (mddev->recovery_cp == MaxSector)
			set_bit(MD_JOURNAL_CLEAN, &mddev->flags);
	}

	conf->min_offset_diff = min_offset_diff;
	rcu_assign_pointer(mddev->thread, conf->thread);
	rcu_assign_pointer(conf->thread, NULL);
	mddev->private = conf;

	/*
	 * Assembling an interrupted COW reshape: recover the in-flight band from
	 * the journal (replay a torn COMMIT / redo an incomplete STAGE) and
	 * reconcile reshape_progress before the reshape thread resumes.  A
	 * disk-count change (classic add-parity/add-data/SHRINK, dcl pool
	 * expansion) has previous_raid_disks != raid_disks; a dcl spare-count
	 * change keeps N (delta_disks == 0) and is spotted by the layout word
	 * moving instead.
	 */
	if (is_raidkm(conf) && conf->reshape_progress != MaxSector &&
	    (conf->previous_raid_disks != conf->raid_disks ||
	     (conf->dcl && mddev->new_layout != mddev->layout))) {
		ret = raidkm_reshape_recover(conf);
		if (ret)
			goto abort;
	}

	for (i = 0; i < conf->raid_disks && conf->previous_raid_disks;
	     i++) {
		rdev = conf->disks[i].rdev;
		if (!rdev)
			continue;
		if (conf->disks[i].replacement &&
		    conf->reshape_progress != MaxSector) {
			/* replacements and reshape simply do not mix. */
			pr_warn("md: cannot handle concurrent replacement and reshape.\n");
			goto abort;
		}
		if (test_bit(In_sync, &rdev->flags))
			continue;
		/* This disc is not fully in-sync.  However if it
		 * just stored parity (beyond the recovery_offset),
		 * when we don't need to be concerned about the
		 * array being dirty.
		 * When reshape goes 'backwards', we never have
		 * partially completed devices, so we only need
		 * to worry about reshape going forwards.
		 */
		/* Hack because v0.91 doesn't store recovery_offset properly. */
		if (mddev->major_version == 0 &&
		    mddev->minor_version > 90)
			rdev->recovery_offset = reshape_offset;

		if (rdev->recovery_offset < reshape_offset) {
			/* We need to check old and new layout */
			if (is_raidkm(conf)) {
				if (!raidkm_only_parity(conf, rdev->raid_disk,
							conf->m,
							conf->raid_disks))
					continue;
			} else if (!only_parity(rdev->raid_disk,
						conf->algorithm,
						conf->raid_disks,
						conf->max_degraded))
				continue;
		}
		if (is_raidkm(conf)) {
			if (!raidkm_only_parity(conf, rdev->raid_disk,
						conf->prev_m,
						conf->previous_raid_disks))
				continue;
		} else if (!only_parity(rdev->raid_disk,
					conf->prev_algo,
					conf->previous_raid_disks,
					conf->max_degraded))
			continue;
		dirty_parity_disks++;
	}

	/*
	 * 0 for a fully functional array, 1 or 2 for a degraded array.
	 */
	mddev->degraded = raid5_calc_degraded(conf);

	if (has_failed(conf)) {
		pr_crit("md/raid:%s: not enough operational devices (%d/%d failed)\n",
			mdname(mddev), mddev->degraded, conf->raid_disks);
		goto abort;
	}

	/* device size must be a multiple of chunk size */
	mddev->dev_sectors &= ~((sector_t)mddev->chunk_sectors - 1);
	mddev->resync_max_sectors = mddev->dev_sectors;

	if (conf->level == RAID_KM_LEVEL &&
	    (mddev->new_layout & RAIDKM_LAYOUT_ROWMAP)) {
		ret = raidkm_rowmap_init(conf);
		if (ret)
			goto abort;
	}
	if (conf->level == RAID_KM_LEVEL &&
	    (mddev->new_layout & RAIDKM_LAYOUT_SNAP)) {
		/* the snapshot metadata: the array does not start without it,
		 * the origin map decides where every row is */
		ret = -EINVAL;
		if (!conf->rowmap)
			pr_err("md/raid:%s: snapshots need the row map\n",
			       mdname(mddev));
		else
			ret = raidkm_snap_init(conf);
		if (ret)
			goto abort;
	}
	if (conf->level == RAID_KM_LEVEL &&
	    (mddev->new_layout & RAIDKM_LAYOUT_LOST)) {
		/* the lost list: the array does not start without it, it
		 * says which blocks must not be served */
		ret = raidkm_lost_init(conf);
		if (!ret)
			ret = raidkm_lost_matrix(conf);
		if (ret)
			goto abort;
		/* members assembled behind, for a bitmap recovery: back with
		 * their own data */
		rdev_for_each(rdev, mddev)
			if (rdev->raid_disk >= 0 && rdev->bdev &&
			    !test_bit(Faulty, &rdev->flags) &&
			    !test_bit(In_sync, &rdev->flags) &&
			    !test_bit(Replacement, &rdev->flags) &&
			    !test_bit(Journal, &rdev->flags))
				raidkm_lost_note_returning(conf, rdev->raid_disk,
					!conf->fullsync &&
					raidkm_lost_member_current(conf, rdev,
							rdev->raid_disk));
	}
	if (conf->level == RAID_KM_LEVEL &&
	    (mddev->new_layout & RAIDKM_LAYOUT_STASH)) {
		ret = -EINVAL;
		if (!conf->lost)
			pr_err("md/raid:%s: the stash needs the lost list\n",
			       mdname(mddev));
		else
			ret = raidkm_stash_init(conf);
		if (ret)
			goto abort;
	}

	if (mddev->degraded > dirty_parity_disks &&
	    mddev->recovery_cp != MaxSector) {
		if (test_bit(MD_HAS_PPL, &mddev->flags))
			pr_crit("md/raid:%s: starting dirty degraded array with PPL.\n",
				mdname(mddev));
		else if (conf->lost && mddev->degraded < conf->m &&
			 raidkm_lost_start_missing(conf))
			pr_warn("md/raid:%s: starting dirty degraded array: each row past the resync point is checked against every parity before its first use; blocks that cannot be rebuilt read as errors (md/rk_lost)\n",
				mdname(mddev));
		else if (mddev->ok_start_degraded)
			pr_crit("md/raid:%s: starting dirty degraded array - data corruption possible.\n",
				mdname(mddev));
		else {
			pr_crit("md/raid:%s: cannot start dirty degraded array.\n",
				mdname(mddev));
			goto abort;
		}
	}

	/* stash mode: a dirty array's half-written stripes put right from
	 * the stash before anything else touches them (read-only: before the
	 * first write, raidkm_lost_bio) */
	if (conf->stash && !mddev->ro) {
		ret = raidkm_stash_start(conf);
		if (ret) {
			pr_err("md/raid:%s: stash: cannot start (%d)\n",
			       mdname(mddev), ret);
			goto abort;
		}
	}

	pr_info("md/raid:%s: raid level %d active with %d out of %d devices, algorithm %d\n",
		mdname(mddev), conf->level,
		mddev->raid_disks-mddev->degraded, mddev->raid_disks,
		mddev->new_layout);

	print_raid5_conf(conf);

	if (conf->reshape_progress != MaxSector) {
		conf->reshape_safe = conf->reshape_progress;
		atomic_set(&conf->reshape_stripes, 0);
		clear_bit(MD_RECOVERY_SYNC, &mddev->recovery);
		clear_bit(MD_RECOVERY_CHECK, &mddev->recovery);
		set_bit(MD_RECOVERY_RESHAPE, &mddev->recovery);
		set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
	}

	/* Ok, everything is just fine now */
	if (mddev->to_remove == &raid5_attrs_group)
		mddev->to_remove = NULL;
	else if (mddev->kobj.sd &&
	    sysfs_create_group(&mddev->kobj, &raid5_attrs_group))
		pr_warn("raid5: failed to create sysfs attributes for %s\n",
			mdname(mddev));
	md_set_array_sectors(mddev, raid5_size(mddev, 0, 0));

	if (!mddev_is_dm(mddev)) {
		ret = raid5_set_limits(mddev);
		if (ret)
			goto abort;
	}

	ret = raid5_create_ctx_pool(conf);
	if (ret)
		goto abort;

	if (log_init(conf, journal_dev, raid5_has_ppl(conf)))
		goto abort;

	/* Native checksum: region pages fault in on demand (no load at assemble),
	 * so this scales past a RAM-sized CRC map. */

	/* Declustered Phase 3/4: an interrupted population OR copy was
	 * restored from the rkdcl journal.  A POPULATING pass self-triggers a
	 * REQUESTED sync (action_store precedent); a COPYING pass rides md's
	 * own RECOVER for the still-recovering replacement, so it only needs
	 * MD_RECOVERY_NEEDED — the copy_request branch intercepts it. */
	if (conf->dcl && conf->reb_pop >= 0 &&
	    conf->reb[conf->reb_pop].state == RKDCL_ASSIGN_COPYING) {
		pr_info("md/raid:%s: declustered: resuming copy of disk %d from mark %llu\n",
			mdname(mddev), conf->reb[conf->reb_pop].disk,
			(unsigned long long)atomic64_read(&conf->reb_mark));
		set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
	} else if (conf->dcl && conf->reb_pop >= 0) {
		pr_info("md/raid:%s: declustered: resuming population of disk %d from mark %llu\n",
			mdname(mddev), conf->reb[conf->reb_pop].disk,
			(unsigned long long)atomic64_read(&conf->reb_mark));
		set_bit(MD_RECOVERY_REQUESTED, &mddev->recovery);
		set_bit(MD_RECOVERY_SYNC, &mddev->recovery);
		set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
	}

	raidkm_csum_epoch_run(conf);
	return 0;
abort:
	md_unregister_thread(mddev, &mddev->thread);
	print_raid5_conf(conf);
	free_conf(conf);
	mddev->private = NULL;
	pr_warn("md/raid:%s: failed to run raid set.\n", mdname(mddev));
	/* ret holds the last step's result: a step that succeeded (the row
	 * map, a reshape recovery) leaves 0 behind, and a later refusal that
	 * jumps here without its own error (the dirty degraded start) would
	 * then report success with mddev->private gone -- md_run() goes on to
	 * pers->size() and dereferences NULL */
	return ret ?: -EIO;
}

static void raid5_free(struct mddev *mddev, void *priv)
{
	struct r5conf *conf = priv;

	/* Native checksum: drain the workqueue + flush dirty region pages on a
	 * clean stop, before the conf and its rdevs go away. */
	raidkm_csum_writeback(conf, false);
	raidkm_csum_epoch_close(conf);
	raidkm_csum_sync_close(conf);
	raidkm_snap_stop(conf);
	raidkm_snap_free(conf);
	raidkm_rowmap_stop(conf);
	free_conf(conf);
	mddev->to_remove = &raid5_attrs_group;
}

static void raid5_status(struct seq_file *seq, struct mddev *mddev)
{
	struct r5conf *conf = mddev->private;
	int i;

	lockdep_assert_held(&mddev->lock);

	seq_printf(seq, " level %d, %dk chunk, algorithm %d", mddev->level,
		conf->chunk_sectors / 2, mddev->layout);
	seq_printf (seq, " [%d/%d] [", conf->raid_disks, conf->raid_disks - mddev->degraded);
	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rdev = READ_ONCE(conf->disks[i].rdev);

		seq_printf (seq, "%s", rdev && test_bit(In_sync, &rdev->flags) ? "U" : "_");
	}
	seq_printf (seq, "]");
}

static void print_raid5_conf(struct r5conf *conf)
{
	struct md_rdev *rdev;
	int i;

	pr_debug("RAID conf printout:\n");
	if (!conf) {
		pr_debug("(conf==NULL)\n");
		return;
	}
	pr_debug(" --- level:%d rd:%d wd:%d\n", conf->level,
	       conf->raid_disks,
	       conf->raid_disks - conf->mddev->degraded);

	for (i = 0; i < conf->raid_disks; i++) {
		rdev = conf->disks[i].rdev;
		if (rdev)
			pr_debug(" disk %d, o:%d, dev:%pg\n",
			       i, !test_bit(Faulty, &rdev->flags),
			       rdev->bdev);
	}
}

static int raid5_spare_active(struct mddev *mddev)
{
	int i;
	struct r5conf *conf = mddev->private;
	struct md_rdev *rdev, *replacement;
	int count = 0;
	unsigned long flags;

	for (i = 0; i < conf->raid_disks; i++) {
		rdev = conf->disks[i].rdev;
		replacement = conf->disks[i].replacement;
		if (replacement
		    && replacement->recovery_offset == MaxSector
		    && !test_bit(Faulty, &replacement->flags)
		    && !test_and_set_bit(In_sync, &replacement->flags)) {
			/* Replacement has just become active. */
			if (!rdev
			    || !test_and_clear_bit(In_sync, &rdev->flags))
				count++;
			if (rdev) {
				/* Replaced device not technically faulty,
				 * but we need to be sure it gets removed
				 * and never re-added.
				 */
				set_bit(Faulty, &rdev->flags);
				sysfs_notify_dirent_safe(
					rdev->sysfs_state);
			}
			sysfs_notify_dirent_safe(replacement->sysfs_state);
		} else if (rdev
		    && rdev->recovery_offset == MaxSector
		    && !test_bit(Faulty, &rdev->flags)
		    && !test_and_set_bit(In_sync, &rdev->flags)) {
			count++;
			sysfs_notify_dirent_safe(rdev->sysfs_state);
			/* lost list: in sync, nothing more to restore */
			raidkm_lost_note_returning(conf, i, false);
		}
	}
	spin_lock_irqsave(&conf->device_lock, flags);
	mddev->degraded = raid5_calc_degraded(conf);
	spin_unlock_irqrestore(&conf->device_lock, flags);
	print_raid5_conf(conf);
	return count;
}

static int raid5_remove_disk(struct mddev *mddev, struct md_rdev *rdev)
{
	struct r5conf *conf = mddev->private;
	int err = 0;
	int number = rdev->raid_disk;
	struct md_rdev **rdevp;
	struct disk_info *p;
	struct md_rdev *tmp;

	print_raid5_conf(conf);
	/* lost list: the member is going; it restores nothing now */
	if (!test_bit(Replacement, &rdev->flags))
		raidkm_lost_note_returning(conf, number, false);
	if (test_bit(Journal, &rdev->flags) && conf->log) {
		/*
		 * we can't wait pending write here, as this is called in
		 * raid5d, wait will deadlock.
		 * neilb: there is no locking about new writes here,
		 * so this cannot be safe.
		 */
		if (atomic_read(&conf->active_stripes) ||
		    atomic_read(&conf->r5c_cached_full_stripes) ||
		    atomic_read(&conf->r5c_cached_partial_stripes)) {
			return -EBUSY;
		}
		log_exit(conf);
		return 0;
	}
	if (unlikely(number >= conf->pool_size))
		return 0;
	p = conf->disks + number;
	if (rdev == p->rdev)
		rdevp = &p->rdev;
	else if (rdev == p->replacement)
		rdevp = &p->replacement;
	else
		return 0;

	if (number >= conf->raid_disks &&
	    conf->reshape_progress == MaxSector)
		clear_bit(In_sync, &rdev->flags);

	if (test_bit(In_sync, &rdev->flags) ||
	    atomic_read(&rdev->nr_pending)) {
		err = -EBUSY;
		goto abort;
	}
	/* Only remove non-faulty devices if recovery
	 * isn't possible.
	 */
	if (!test_bit(Faulty, &rdev->flags) &&
	    raidkm_recovery_can_remove(mddev, conf) &&
	    !has_failed(conf) &&
	    (!p->replacement || p->replacement == rdev) &&
	    number < conf->raid_disks) {
		err = -EBUSY;
		goto abort;
	}
	WRITE_ONCE(*rdevp, NULL);
	if (!err) {
		err = log_modify(conf, rdev, false);
		if (err)
			goto abort;
	}

	tmp = p->replacement;
	if (tmp) {
		/* We must have just cleared 'rdev' */
		WRITE_ONCE(p->rdev, tmp);
		clear_bit(Replacement, &tmp->flags);
		WRITE_ONCE(p->replacement, NULL);

		if (!err)
			err = log_modify(conf, tmp, true);
	}

	clear_bit(WantReplacement, &rdev->flags);
abort:

	print_raid5_conf(conf);
	return err;
}

static int raid5_add_disk(struct mddev *mddev, struct md_rdev *rdev)
{
	struct r5conf *conf = mddev->private;
	int ret, err = -EEXIST;
	int disk;
	struct disk_info *p;
	struct md_rdev *tmp;
	int first = 0;
	int last = conf->raid_disks - 1;
	bool copy_eligible;

	if (!raidkm_snap_room(conf, rdev)) {
		/* the snapshot metadata goes to every member, written whole
		 * before the rebuild: it has to fit */
		pr_err("md/raid:%s: snap: %pg is too small for the data, the row map and the snapshot metadata\n",
		       mdname(mddev), rdev->bdev);
		return -EINVAL;
	}

	if (test_bit(Journal, &rdev->flags)) {
		if (conf->log)
			return -EBUSY;
		/* the lost list refuses a journal: the array would not start
		 * again (raidkm_lost_init) */
		if (conf->lost)
			return -EINVAL;

		rdev->raid_disk = 0;
		/*
		 * The array is in readonly mode if journal is missing, so no
		 * write requests running. We should be safe
		 */
		ret = log_init(conf, rdev, false);
		if (ret)
			return ret;

		ret = r5l_start(conf->log);
		if (ret)
			return ret;

		return 0;
	}
	if (raidkm_recovery_add_busy(mddev, conf))
		return -EBUSY;

	if (rdev->saved_raid_disk < 0 && has_failed(conf))
		/* no point adding a device */
		return -EINVAL;

	/* row map: the rows an earlier recovery skipped are not in sync on
	 * this member (raidkm_rowmap_rec_skipped()) */
	if (conf->rowmap)
		raidkm_rowmap_member_added(conf);

	/*
	 * Declustered Phase 3/3b rebalance v1 (population design note §5): a
	 * replacement may not join mid-population, and joining an array with
	 * assignments first RETIRES ALL of them — under a full quiesce,
	 * journal-first — after which every X-slot is a plain failed slot
	 * again (parity is always consistent with logical content, so
	 * decode serves reads) and the stock recovery below rebuilds the
	 * replacement exactly like the Phase-2-validated rebuild leg.
	 *
	 * ALL-OR-NOTHING is a correctness rule, not laziness: with chained
	 * redirects, dropping only the replaced disk's assignment while
	 * another assignment's chain traverses it would leave that other
	 * assignment's spare content pointing at the BLANK replacement
	 * (stale-spare reads) — and stock RECOVER only rebuilds the
	 * replacement's own slots, not spare-column content it hosts for
	 * others.  Dropping every assignment is always safe (§5: redirect
	 * off => decodable); auto-arm (or the operator) re-populates the
	 * still-missing disks afterwards.  The spare columns are freed;
	 * their stale content is never mapped.  Copy-aware partial retire
	 * is the Phase-4 fast path.
	 */
	/*
	 * Declustered Phase 4 copy-from-spare (declustered-rebalance-copy-
	 * design.md §13): if the replacement can fill the slot of a
	 * POPULATED assignment, don't retire — admit it recovering and arm
	 * COPYING (below, after the admit loop) so md's RECOVER copies X's
	 * already-populated content instead of decoding.  MULTI-ASSIGNMENT
	 * aware: the copy sources every row from the chain endpoint
	 * (raidkm_dcl_copy_src), so R receives X's full role — its own
	 * group columns AND spare content X hosts for OTHER assignments'
	 * chains — and completion retires ONLY the copied assignment
	 * (raidkm_dcl_retire_one), leaving the others' populated spares
	 * intact.  Every OTHER assignment must itself be POPULATED (a
	 * mid-flight pass is excluded by reb_pop, and copy_src resolves
	 * chains through steady POPULATED hops only).  Ineligible shapes
	 * fall back to the validated retire-all leg.
	 *
	 * Native checksum composes with the copy: each copied block's stored
	 * CRC is MIGRATED from the source (chain endpoint) disk's key to R's
	 * alongside the bytes (raidkm_dcl_csum_migrate in the copy workers),
	 * so R's content stays verified end-to-end — a torn or rotted copy
	 * is caught by the migrated CRC on first read and healed by decode.
	 */
	copy_eligible = false;
	if (conf->dcl && conf->reb_pop < 0 && conf->nreb &&
	    /* the copy buffers are chunk-order contiguous pages; a chunk
	     * too large to buffer takes the decode leg */
	    get_order((unsigned int)conf->chunk_sectors << 9) <=
		MAX_PAGE_ORDER) {
		int i;
		bool all_pop = true, fillable = false;

		for (i = 0; i < conf->nreb; i++) {
			if (conf->reb[i].state != RKDCL_ASSIGN_POPULATED)
				all_pop = false;
			else if (conf->disks[conf->reb[i].disk].rdev == NULL &&
				 (rdev->raid_disk < 0 ||
				  rdev->raid_disk == conf->reb[i].disk))
				fillable = true;
		}
		copy_eligible = all_pop && fillable;
	}

	if (conf->dcl && !copy_eligible) {
		if (conf->reb_pop >= 0)
			return -EBUSY;
		if (conf->nreb) {
			ret = raidkm_dcl_retire_all(mddev, "replacement add");
			if (ret)
				return ret;
		}
	}

	if (rdev->raid_disk >= 0)
		first = last = rdev->raid_disk;

	/*
	 * find the disk ... but prefer rdev->saved_raid_disk
	 * if possible.
	 */
	if (rdev->saved_raid_disk >= first &&
	    rdev->saved_raid_disk <= last &&
	    conf->disks[rdev->saved_raid_disk].rdev == NULL)
		first = rdev->saved_raid_disk;

	for (disk = first; disk <= last; disk++) {
		p = conf->disks + disk;
		if (p->rdev == NULL) {
			clear_bit(In_sync, &rdev->flags);
			rdev->raid_disk = disk;
			if (rdev->saved_raid_disk != disk)
				conf->fullsync = 1;
			/* lost list: back with its own data (a bitmap
			 * re-add), or a new disk in the slot */
			raidkm_lost_note_returning(conf, disk,
					raidkm_lost_member_current(conf, rdev,
								   disk));
			WRITE_ONCE(p->rdev, rdev);

			err = log_modify(conf, rdev, true);

			goto out;
		}
	}
	for (disk = first; disk <= last; disk++) {
		p = conf->disks + disk;
		tmp = p->rdev;
		if (test_bit(WantReplacement, &tmp->flags) &&
		    mddev->reshape_position == MaxSector &&
		    p->replacement == NULL) {
			clear_bit(In_sync, &rdev->flags);
			set_bit(Replacement, &rdev->flags);
			rdev->raid_disk = disk;
			err = 0;
			conf->fullsync = 1;
			WRITE_ONCE(p->replacement, rdev);
			break;
		}
	}
out:
	/* Phase 4: copy_eligible deferred the retire-all in the hope that
	 * the replacement fills a POPULATED assignment's slot.  Resolve now
	 * that the admit picked a slot:
	 *
	 *  - landed at an assignment's X: arm COPYING for THAT assignment
	 *    under a full quiesce (a lock-free reader must never pair the
	 *    NEW state with the STALE mark (dev_sectors from the completed
	 *    population): covered=true would route a write to blank R and
	 *    lose it from the spare).
	 *  - landed elsewhere (a non-assigned empty slot won), or the
	 *    COPYING journal failed: the deferred retire-all is REQUIRED
	 *    before any stock RECOVER runs — under POPULATED the redirect
	 *    sends an assigned slot's rebuild writes to the spare (R
	 *    reaches In_sync without ever being written), and stock RECOVER
	 *    never rebuilds hosted spare content for surviving assignments.
	 *  - retire journal ALSO failed: un-admit R and fail the add — no
	 *    state may run stock recovery under a live assignment. */
	if (!err && copy_eligible) {
		int idx = -1, i;
		int jerr = 0;

		for (i = 0; i < conf->nreb; i++)
			if (conf->reb[i].disk == rdev->raid_disk &&
			    conf->reb[i].state == RKDCL_ASSIGN_POPULATED) {
				idx = i;
				break;
			}
		if (idx >= 0) {
			u64 m0, jm0;

			raid5_quiesce(mddev, 1);
			m0 = (u64)atomic64_read(&conf->reb_mark);
			jm0 = conf->reb_journal_mark;
			atomic64_set(&conf->reb_mark, 0);
			conf->reb_journal_mark = 0;
			conf->reb[idx].state = RKDCL_ASSIGN_COPYING;
			WRITE_ONCE(conf->reb_pop, idx);
			atomic64_set(&conf->reb_copy_decoded, 0);
			jerr = raidkm_dcl_journal_write(conf, true);
			if (jerr) {
				/* full rollback, marks included: POPULATED
				 * never reads the mark today, but a
				 * mark-0-under-POPULATED remnant is a trap
				 * for any future mark-aware consumer */
				conf->reb[idx].state = RKDCL_ASSIGN_POPULATED;
				WRITE_ONCE(conf->reb_pop, -1);
				atomic64_set(&conf->reb_mark, m0);
				conf->reb_journal_mark = jm0;
			}
			raid5_quiesce(mddev, 0);
			if (!jerr)
				pr_info("md/raid:%s: declustered: copy-from-spare rebalance armed for disk %d (spare col %d) -> replacement (%d assignment(s) active)\n",
					mdname(mddev), conf->reb[idx].disk,
					conf->reb[idx].spare, conf->nreb);
		}
		if (idx < 0 || jerr) {
			jerr = raidkm_dcl_retire_all(mddev, idx >= 0 ?
				"copy arm journal failed" :
				"replacement filled a different slot");
			if (jerr) {
				/* can't journal ANY safe state: un-admit R
				 * (md's add path unbinds the rdev on error)
				 * rather than run stock recovery under a
				 * live assignment */
				p = conf->disks + rdev->raid_disk;
				if (p->rdev == rdev)
					WRITE_ONCE(p->rdev, NULL);
				log_modify(conf, rdev, false);
				err = jerr;
			}
		}
	}
	if (!err) {
		raidkm_lost_note_member_added(conf);
		raidkm_stash_note_member_added(conf);
	}
	print_raid5_conf(conf);
	return err;
}

static int raid5_resize(struct mddev *mddev, sector_t sectors)
{
	/* no resync is happening, and there is enough space
	 * on all devices, so we can resize.
	 * We need to make sure resync covers any new space.
	 * If the array is shrinking we should possibly wait until
	 * any io in the removed space completes, but it hardly seems
	 * worth it.
	 */
	sector_t newsize;

	/* row map v1: the map sits right after the data area; so does the
	 * lost list */
	if ((((struct r5conf *)mddev->private)->rowmap ||
	     ((struct r5conf *)mddev->private)->lost) &&
	    sectors != mddev->dev_sectors)
		return -EOPNOTSUPP;
	struct r5conf *conf = mddev->private;
	int ret;

	if (raid5_has_log(conf) || raid5_has_ppl(conf))
		return -EINVAL;

	/*
	 * Declustered: the map is per-row (hashed), so a member-size GROW is
	 * just more rows at the tail of every disk — same N/g/m/s/seed, no
	 * permutation change.  What does move is the rkdcl metadata block,
	 * which sits AT dev_sectors on every member: write it at the NEW
	 * offset first (the old block stays valid at the old offset), persist
	 * the superblock's new dev_sectors, and only then expose the new
	 * capacity — every crash window reads a valid block at the offset its
	 * superblock points to.  The new rows hold garbage, so a resync from
	 * the old size parity-initializes them (recovery_cp below).
	 */
	if (conf->dcl) {
		sector_t old_ds = mddev->dev_sectors;

		sectors &= ~((sector_t)conf->chunk_sectors - 1);
		if (sectors < old_ds)
			return -EINVAL;		/* shrink: deferred */
		if (conf->prev_dcl || mddev->reshape_position != MaxSector)
			return -EBUSY;		/* reshape in flight */
		if (conf->nreb)
			return -EBUSY;		/* live spare assignment: the
						 * rkdcl POPULATED mark sentinel
						 * is dev_sectors itself */
		if (mddev->degraded)
			return -EINVAL;		/* v1: healthy pool only */
		if (conf->csum)
			return -EOPNOTSUPP;	/* CRC region sits past
						 * dev_sectors; relocation is a
						 * follow-up */
		newsize = raid5_size(mddev, sectors, mddev->raid_disks);
		if (mddev->external_size && mddev->array_sectors > newsize)
			return -EINVAL;
		if (mddev->bitmap) {
			ret = raidkm_bitmap_resize(mddev, sectors, 0, false);
			if (ret)
				return ret;
		}
		mddev->dev_sectors = sectors;
		if (sectors != old_ds) {
			ret = raidkm_dcl_journal_write(conf, true);
			if (ret) {
				mddev->dev_sectors = old_ds;
				pr_warn("md/raid:%s: declustered: resize aborted — could not write the rkdcl block at the new size\n",
					mdname(mddev));
				return ret;
			}
			set_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags);
			md_update_sb(mddev, 1);
		}
		md_set_array_sectors(mddev, newsize);
		if (sectors > old_ds && mddev->recovery_cp > old_ds) {
			mddev->recovery_cp = old_ds;
			/* the new rows were never written, so their bitmap
			 * bits are clean and the scoped-skip in sync_request
			 * would pass over exactly the region that needs its
			 * parity initialized — force the sweep (it starts at
			 * recovery_cp, so only the new rows are visited;
			 * cleared again when the sync completes) */
			conf->fullsync = 1;
			set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
		}
		mddev->resync_max_sectors = sectors;
		return 0;
	}
	sectors &= ~((sector_t)conf->chunk_sectors - 1);
	newsize = raid5_size(mddev, sectors, mddev->raid_disks);
	if (mddev->external_size &&
	    mddev->array_sectors > newsize)
		return -EINVAL;

	if (mddev->bitmap) {
		ret = raidkm_bitmap_resize(mddev, sectors, 0, false);
		if (ret)
			return ret;
	}

	md_set_array_sectors(mddev, newsize);
	if (sectors > mddev->dev_sectors &&
	    mddev->recovery_cp > mddev->dev_sectors) {
		mddev->recovery_cp = mddev->dev_sectors;
		set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
	}
	mddev->dev_sectors = sectors;
	mddev->resync_max_sectors = sectors;
	return 0;
}

static int check_stripe_cache(struct mddev *mddev)
{
	/* Can only proceed if there are plenty of stripe_heads.
	 * We need a minimum of one full stripe,, and for sensible progress
	 * it is best to have about 4 times that.
	 * If we require 4 times, then the default 256 4K stripe_heads will
	 * allow for chunk sizes up to 256K, which is probably OK.
	 * If the chunk size is greater, user-space should request more
	 * stripe_heads first.
	 */
	struct r5conf *conf = mddev->private;
	if (((mddev->chunk_sectors << 9) / RAID5_STRIPE_SIZE(conf)) * 4
	    > conf->min_nr_stripes ||
	    ((mddev->new_chunk_sectors << 9) / RAID5_STRIPE_SIZE(conf)) * 4
	    > conf->min_nr_stripes) {
		pr_warn("md/raid:%s: reshape: not enough stripes.  Needed %lu\n",
			mdname(mddev),
			((max(mddev->chunk_sectors, mddev->new_chunk_sectors) << 9)
			 / RAID5_STRIPE_SIZE(conf))*4);
		return 0;
	}
	return 1;
}

static int check_reshape(struct mddev *mddev)
{
	struct r5conf *conf = mddev->private;

	if (raid5_has_log(conf) || raid5_has_ppl(conf))
		return -EINVAL;
	/* lost list v1: its entries are member positions of this geometry */
	if (conf->lost && (mddev->delta_disks ||
			   mddev->new_layout != mddev->layout ||
			   mddev->new_chunk_sectors != mddev->chunk_sectors)) {
		pr_err("md/raid:%s: lost list: a reshape is not supported\n",
		       mdname(mddev));
		return -EOPNOTSUPP;
	}
	if (mddev->delta_disks == 0 &&
	    mddev->new_layout == mddev->layout &&
	    mddev->new_chunk_sectors == mddev->chunk_sectors)
		return 0; /* nothing to do */
	if (has_failed(conf))
		return -EINVAL;
	if (mddev->delta_disks < 0 && mddev->reshape_position == MaxSector) {
		/* We might be able to shrink, but the devices must
		 * be made bigger first.
		 * For raid6, 4 is the minimum size.
		 * Otherwise 2 is the minimum
		 */
		int min = 2;
		if (is_raid6_math(mddev->level))
			min = 4;
		if (mddev->raid_disks + mddev->delta_disks < min)
			return -EINVAL;
	}

	if (!check_stripe_cache(mddev))
		return -ENOSPC;

	if (mddev->new_chunk_sectors > mddev->chunk_sectors ||
	    mddev->delta_disks > 0)
		if (resize_chunks(conf,
				  conf->previous_raid_disks
				  + max(0, mddev->delta_disks),
				  max(mddev->new_chunk_sectors,
				      mddev->chunk_sectors)
			    ) < 0)
			return -ENOMEM;

	if (conf->previous_raid_disks + mddev->delta_disks <= conf->pool_size)
		return 0; /* never bother to shrink */
	return resize_stripes(conf, (conf->previous_raid_disks
				     + mddev->delta_disks));
}

/*
 * Declustered pool-expansion reshape start (N -> N', g/m/s fixed).  A dedicated
 * path (NOT the classic add-parity/add-data body, which rebuilds EC tables and
 * assumes the raid456 slot map): pool expansion keeps k and m, so the group EC
 * tables are unchanged.  We build the NEW permutation map from the staged seed,
 * install it as conf->dcl with the OLD map preserved as conf->prev_dcl, admit
 * the g new pool disks as In_sync members, arm the frontier at row 0, and hand
 * off to md_do_sync -> raidkm_reshape_dcl_cow.  Preconditions (healthy pool, no
 * live spare assignment) are enforced here and by the trigger.
 */
static int raidkm_dcl_start_reshape(struct mddev *mddev)
{
	struct r5conf *conf = mddev->private;
	struct dcl_geom *oge = conf->dcl, *nge;
	int newN = conf->raid_disks + mddev->delta_disks;
	int new_g, new_m, new_s, new_k;
	bool ec_change, backward;
	sector_t total_rows;
	unsigned char *new_a = NULL, *new_gg = NULL, *new_gb = NULL;
	struct md_rdev *rdev;
	unsigned long flags;

	if (test_bit(MD_RECOVERY_RUNNING, &mddev->recovery))
		return -EBUSY;
	if (!check_stripe_cache(mddev))
		return -ENOSPC;
	if (has_failed(conf) || mddev->degraded)
		return -EINVAL;			/* v1: healthy pool only */
	if (conf->nreb)
		return -EBUSY;			/* v1: no live spare assignment */
	/* native csum: the band verifies each migrated block against its stored
	 * CRC (fail-closed on rot) and re-keys the row's CRCs after the home
	 * write — see raidkm_reshape_verify_src / _csum_rekey. */
	if (mddev->recovery_cp < MaxSector)
		return -EBUSY;
	/* delta_disks == 0 is only a spare-count change (s, and hence ngroups,
	 * move; the pool size stays) — it must carry a new layout word. */
	if (mddev->delta_disks == 0 &&
	    (mddev->new_layout < 0 || mddev->new_layout == mddev->layout))
		return -EINVAL;

	/*
	 * The NEW declustered geometry comes from the staged new_layout word
	 * (g/m/s) plus the new pool size.  Pool expansion leaves the layout word
	 * unchanged (g/m/s fixed, only N and the seed move); the group-geometry
	 * reshapes — add-parity (m+1), add-data (k+1), spare-count (s+/-1) —
	 * change it.  Deriving from new_layout keeps a single path for all of
	 * them and is identical to the old behaviour when new_layout == layout.
	 */
	{
		int lay = (mddev->new_layout >= 0) ? mddev->new_layout
						   : mddev->layout;
		new_g = RAIDKM_LAYOUT_DCL_G(lay);
		new_m = raidkm_layout_m(lay);
		new_s = RAIDKM_LAYOUT_DCL_S(lay);
	}
	new_k = new_g - new_m;
	ec_change = (new_m != oge->m || new_k != oge->k);
	if (new_g < new_m + 1 || new_s < 1 || newN < new_g + new_s ||
	    (newN - new_s) % new_g)			/* C1 for the NEW geometry */
		return -EINVAL;
	if (new_m < 2 || new_m > RAIDKM_MAX_M)
		return -EINVAL;
	backward = (unsigned int)((newN - new_s) / new_g) * new_k <
		   (unsigned int)oge->ngroups * oge->k;
	if (backward) {
		sector_t rows = mddev->dev_sectors, newcap;

		/* v1 backward kinds, re-validated here (not just in the
		 * trigger) so the raw-sysfs raid_disks path can never start
		 * an unguarded capacity-shrinking reshape:
		 * - pool shrink: exactly one group's worth of disks removed,
		 *   layout word (g/m/s) fixed;
		 * - spare-count increase: fixed device set, only s moves
		 *   (g/m fixed => ec_change false). */
		if (mddev->delta_disks < 0) {
			if (ec_change || new_g != oge->g || new_s != oge->s ||
			    newN != conf->raid_disks - (int)new_g)
				return -EINVAL;
		} else {
			if (mddev->delta_disks > 0 || ec_change ||
			    new_g != oge->g)
				return -EINVAL;
		}
		/* array-size-first: the in-use size must already fit the
		 * smaller geometry, or the backward walk would migrate over
		 * live tail data (dcl-shrink-design.md §4). */
		sector_div(rows, conf->chunk_sectors);
		newcap = rows * ((newN - new_s) / new_g) * new_k *
			(sector_t)conf->chunk_sectors;
		if (mddev->array_sectors > newcap) {
			pr_warn("md/raid:%s: declustered shrink needs array-size-first: array is %llu sectors, new geometry holds %llu\n",
				mdname(mddev),
				(unsigned long long)mddev->array_sectors,
				(unsigned long long)newcap);
			return -ENOSPC;
		}
	}

	/*
	 * Build the NEW group EC tables when the group's (k,m) changes
	 * (add-parity / add-data).  Sleepable + before touching conf, so a
	 * failure leaves the array at its old geometry.  Installed (and the old
	 * set demoted to prev_ec_*) under device_lock below.
	 */
	if (ec_change &&
	    raidkm_build_ec(new_m, new_k, GFP_KERNEL, &new_a, &new_gg, &new_gb))
		return -ENOMEM;

	/* build the NEW map (nbase inherited; N, g/m/s and seed per new_layout) */
	nge = raidkm_dcl_geom_new(newN, new_g, new_m, new_s, oge->nbase,
				  conf->reshape_new_seed);
	if (!nge) {
		kfree(new_a);
		kfree(new_gg);
		kfree(new_gb);
		return -ENOMEM;
	}

	total_rows = mddev->dev_sectors;
	sector_div(total_rows, conf->chunk_sectors);

	atomic_set(&conf->reshape_stripes, 0);
	spin_lock_irq(&conf->device_lock);
	write_seqcount_begin(&conf->gen_lock);
	conf->previous_raid_disks = conf->raid_disks;
	conf->raid_disks = newN;
	/*
	 * Backward (capacity-shrinking): the frontier rests at 0, which under
	 * the flipped selector rule means all-migrated — so ARM it at the top
	 * row BEFORE publishing prev_dcl, with a write barrier, so any
	 * selector that observes prev non-NULL also observes the armed
	 * frontier (pairs with the smp_rmb() in raidkm_dcl_geom_for_row/
	 * _for_chunk).  Forward keeps the resting 0: under the forward rule
	 * that is fail-safe-old for every row.
	 */
	conf->reshape_frontier_row = backward ? total_rows : 0;
	smp_wmb();
	conf->prev_dcl = oge;			/* OLD map: un-migrated rows */
	conf->dcl = nge;			/* NEW map: migrated rows */
	conf->prev_chunk_sectors = conf->chunk_sectors;
	conf->prev_algo = conf->algorithm;
	/* the NEW layout word (g/m/s) — persisted to the SB at finish_reshape
	 * (mddev->layout = conf->algorithm).  Unchanged for pool expansion. */
	conf->algorithm = (mddev->new_layout >= 0) ? mddev->new_layout
						   : mddev->layout;
	if (ec_change) {
		/* the un-migrated region keeps decoding with the old (k,m); the
		 * migrated region uses the new — demote current tables to prev_*
		 * and install the freshly built set.  max_degraded tracks the
		 * larger m so stripe buffers fit either region. */
		conf->prev_m = oge->m;
		conf->m = new_m;
		conf->max_degraded = max(new_m, (int)oge->m);
		conf->prev_ec_a_matrix    = conf->ec_a_matrix;
		conf->prev_ec_g_tbls_gfni = conf->ec_g_tbls_gfni;
		conf->prev_ec_g_tbls_base = conf->ec_g_tbls_base;
		conf->ec_a_matrix    = new_a;
		conf->ec_g_tbls_gfni = new_gg;
		conf->ec_g_tbls_base = new_gb;
	}
	conf->generation++;
	smp_mb();
	if (backward) {
		/* descending: progress rests at the frontier's logical span
		 * end == the NEW geometry's full size; everything below it is
		 * ahead-of-reshape (OLD map, previous=1) per the backwards
		 * ahead_of_reshape() rule. */
		conf->reshape_progress = total_rows *
			(sector_t)nge->ngroups * nge->k * conf->chunk_sectors;
	} else {
		conf->reshape_progress = 0;	/* forward; frontier at row 0 */
	}
	conf->reshape_safe = conf->reshape_progress;
	write_seqcount_end(&conf->gen_lock);
	spin_unlock_irq(&conf->device_lock);

	/* drain any I/O that proceeded assuming no reshape */
	raid5_quiesce(mddev, true);
	raid5_quiesce(mddev, false);

	/*
	 * The pulse above also retires the previous reshape's map for good: it
	 * drains every stripe-path and aligned-read holder, so nobody can still
	 * be inside a selector that loaded that pointer.  (This runs in user
	 * context — a sysfs trigger / mdadm --grow — where quiescing is safe,
	 * unlike raid5_finish_reshape's raid5d context, which is why the free
	 * is deferred to here.)
	 */
	if (conf->dcl_retired) {
		raidkm_dcl_geom_destroy(conf->dcl_retired);
		conf->dcl_retired = NULL;
	}

	/* admit the g new pool disks (added as spares by mdadm --add) as
	 * In_sync members — their columns are filled by the migration, not a
	 * rebuild.  nreb==0, so raid5_add_disk takes the stock slot-assign path.
	 * A shrink admits nothing: the departing slots (>= newN) stay In_sync
	 * members serving OLD-map reads until finalize ejects them. */
	if (mddev->delta_disks >= 0)
		rdev_for_each(rdev, mddev)
			if (rdev->raid_disk < 0 && !test_bit(Faulty, &rdev->flags)) {
				if (raid5_add_disk(mddev, rdev) == 0) {
					set_bit(In_sync, &rdev->flags);
					sysfs_link_rdev(mddev, rdev);
				}
			}
	spin_lock_irqsave(&conf->device_lock, flags);
	mddev->degraded = raid5_calc_degraded(conf);
	spin_unlock_irqrestore(&conf->device_lock, flags);

	mddev->raid_disks = conf->raid_disks;
	mddev->reshape_position = conf->reshape_progress;
	set_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags);

	/* invalidate any stale reshape journal on every member (incl. the new
	 * ones) before the migration arms */
	{
		struct raidkm_reshape_ctx ctx = {
			.jseq		= 0,
			.old_m		= conf->prev_dcl->m,
			.new_m		= conf->dcl->m,
			.old_raid_disks	= conf->previous_raid_disks,
			.new_raid_disks	= conf->raid_disks,
			.chunk_sectors	= conf->chunk_sectors,
			.scratch_rows	= conf->chunk_sectors / RAIDKM_PAGE_SECTORS,
			.kind		= RAIDKM_RESHAPE_KIND_DCL_POOL,
			.dcl_g		= conf->dcl->g,
			.dcl_s		= conf->dcl->s,
			.dcl_nbase	= conf->dcl->nbase,
			.dcl_old_g	= conf->prev_dcl->g,
			.dcl_old_s	= conf->prev_dcl->s,
			.dcl_old_seed	= conf->prev_dcl->seed,
			.dcl_new_seed	= conf->dcl->seed,
			.frontier_row	= backward ? total_rows : 0,
		};

		if (raidkm_reshape_journal_init(conf, &ctx))
			pr_warn("md/raidkm:%s: dcl reshape journal init failed on all members\n",
				mdname(mddev));
	}

	clear_bit(MD_RECOVERY_SYNC, &mddev->recovery);
	clear_bit(MD_RECOVERY_CHECK, &mddev->recovery);
	clear_bit(MD_RECOVERY_DONE, &mddev->recovery);
	set_bit(MD_RECOVERY_RESHAPE, &mddev->recovery);
	set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
	conf->reshape_checkpoint = jiffies;
	pr_info("md/raid:%s: declustered reshape started: N %d->%d g %u->%u m %u->%u s %u->%u (ngroups %u->%u), new seed 0x%llx\n",
		mdname(mddev), conf->previous_raid_disks, newN,
		oge->g, nge->g, oge->m, nge->m, oge->s, nge->s,
		oge->ngroups, nge->ngroups,
		(unsigned long long)conf->reshape_new_seed);
	md_new_event();
	return 0;
}

static int raid5_start_reshape(struct mddev *mddev)
{
	struct r5conf *conf = mddev->private;
	struct md_rdev *rdev;
	int spares = 0;

	/* no back-off left from an earlier reshape of this array
	 * (raidkm_reshape_band_backoff).  Not at sector 0 of a sync pass:
	 * a failed band returns no progress, md ends the pass and starts it
	 * again from 0 at once, and the back-off has to carry over that.
	 * An assembled array starts with a fresh conf. */
	conf->reshape_retry_ms = 0;
	if (conf->dcl)
		return raidkm_dcl_start_reshape(mddev);
	int i;
	unsigned long flags;
	unsigned char *new_a = NULL, *new_gg = NULL, *new_gb = NULL;

	if (test_bit(MD_RECOVERY_RUNNING, &mddev->recovery))
		return -EBUSY;

	if (!check_stripe_cache(mddev))
		return -ENOSPC;

	if (has_failed(conf))
		return -EINVAL;

	/* raid5 can't handle concurrent reshape and recovery */
	if (mddev->recovery_cp < MaxSector)
		return -EBUSY;
	for (i = 0; i < conf->raid_disks; i++)
		if (conf->disks[i].replacement)
			return -EBUSY;

	rdev_for_each(rdev, mddev) {
		if (!test_bit(In_sync, &rdev->flags)
		    && !test_bit(Faulty, &rdev->flags))
			spares++;
	}

	if (spares - mddev->degraded < mddev->delta_disks - conf->max_degraded)
		/* Not enough devices even to make a degraded array
		 * of that size
		 */
		return -EINVAL;

	/* Refuse to reduce size of the array.  Any reductions in
	 * array size must be through explicit setting of array_size
	 * attribute.
	 *
	 * raidkm m-changes need the NEW geometry evaluated with the STAGED
	 * parity count: pre-switch conf->m is still the old m, so
	 * raid5_size(new N) would pair new N with old m and report k∓1.
	 * A remove-parity keeps capacity at k (k fixed, one parity disk
	 * dropped) and must pass this gate as an equality.
	 */
	{
		sector_t newcap;

		if (is_raidkm(conf) && mddev->new_layout >= 0 &&
		    raidkm_layout_m(mddev->new_layout) != conf->m) {
			sector_t sec = mddev->dev_sectors &
				~((sector_t)conf->chunk_sectors - 1);

			newcap = sec * (conf->raid_disks + mddev->delta_disks -
					raidkm_layout_m(mddev->new_layout));
		} else {
			newcap = raid5_size(mddev, 0,
					    conf->raid_disks + mddev->delta_disks);
		}
		if (newcap < mddev->array_sectors) {
			pr_warn("md/raid:%s: array size must be reduced before number of disks\n",
				mdname(mddev));
			return -EINVAL;
		}
	}

	/*
	 * raidkm: the data-disk count k is about to change, so build the EC
	 * matrix/tables for the new geometry now — while sleepable and holding
	 * no lock — so an allocation failure aborts cleanly with the array still
	 * at its old geometry.  They are installed (and the old set demoted to
	 * prev_ec_*) under device_lock together with the geometry change below.
	 */
	if (is_raidkm(conf)) {
		/*
		 * The new geometry's parity count comes from new_layout: for an
		 * add-parity reshape it is conf->m + 1, for a grow-data reshape it
		 * equals conf->m.  Build the new EC tables for (new_m, new_k); for
		 * add-parity new_k == k (data count unchanged), for grow-data new_m
		 * == m so this matches the previous fixed-m behavior.
		 */
		int new_m = raidkm_layout_m(mddev->new_layout);
		int nk = (conf->raid_disks + mddev->delta_disks) - new_m;

		if (raidkm_build_ec(new_m, nk, GFP_KERNEL,
				    &new_a, &new_gg, &new_gb))
			return -ENOMEM;
	}

	atomic_set(&conf->reshape_stripes, 0);
	/*
	 * QUIESCE-BRACKET the geometry switch (same rule as the live
	 * group_thread_cnt swap): the raidkm EC accessors (raidkm_sh_m /
	 * raidkm_a_matrix / raidkm_g_* via raidkm_sh_prev) re-derive a
	 * stripe's geometry LOCK-FREE on every call, so a stripe mid-compute
	 * during the swap below can observe it TORN — e.g. sh->disks already
	 * matching previous_raid_disks while prev_ec_* is still the
	 * steady-state NULL, or new-k tables applied at the old width.
	 * Observed as an intermittent fio verify hdr_fail within ~ms of a
	 * shrink start under load (KASAN widens the window; any classic
	 * reshape kind is exposed in principle).  The gen_lock seqcount only
	 * protects make_stripe_request's classification, not these per-call
	 * reads.  Drain every active stripe first; the switch then runs with
	 * nothing in flight, and the pulse release below doubles as the old
	 * "requests that assumed no reshape" drain.  User/sysfs context —
	 * quiescing is legal here (never from raid5d).
	 */
	raid5_quiesce(mddev, true);
	spin_lock_irq(&conf->device_lock);
	write_seqcount_begin(&conf->gen_lock);
	conf->previous_raid_disks = conf->raid_disks;
	conf->raid_disks += mddev->delta_disks;
	if (is_raidkm(conf)) {
		/*
		 * Record the previous parity count and switch to the new one.  For
		 * add-parity new_m = m + 1 (the before-region keeps prev_m, the
		 * after-region uses m); for REMOVE-parity new_m = m - 1 (mirrored);
		 * for grow/shrink-data new_m == m so prev_m == m and this is a
		 * no-op.  max_degraded tracks the LARGER of the two m's so the
		 * stripe-cache buffers are big enough for either region's parity
		 * (failure ACCEPTANCE keys on the smaller side — see has_failed).
		 */
		conf->prev_m = conf->m;
		conf->m = raidkm_layout_m(mddev->new_layout);
		conf->max_degraded = max_t(int, conf->prev_m, conf->m);
		/* Demote the current EC tables to prev_* (the not-yet-reshaped
		 * region keeps using them) and install the new tables built
		 * above.  Pointer-only, safe under device_lock. */
		conf->prev_ec_a_matrix     = conf->ec_a_matrix;
		conf->prev_ec_g_tbls_gfni  = conf->ec_g_tbls_gfni;
		conf->prev_ec_g_tbls_base  = conf->ec_g_tbls_base;
		conf->ec_a_matrix     = new_a;
		conf->ec_g_tbls_gfni  = new_gg;
		conf->ec_g_tbls_base  = new_gb;
	}
	conf->prev_chunk_sectors = conf->chunk_sectors;
	conf->chunk_sectors = mddev->new_chunk_sectors;
	conf->prev_algo = conf->algorithm;
	conf->algorithm = mddev->new_layout;
	conf->generation++;
	/* Code that selects data_offset needs to see the generation update
	 * if reshape_progress has been set - so a memory barrier needed.
	 */
	smp_mb();
	if (mddev->reshape_backwards)
		conf->reshape_progress = raid5_size(mddev, 0, 0);
	else
		conf->reshape_progress = 0;
	conf->reshape_safe = conf->reshape_progress;
	write_seqcount_end(&conf->gen_lock);
	spin_unlock_irq(&conf->device_lock);

	/* Release the bracket taken above the switch.  (This also covers the
	 * old post-switch pulse's job: requests that proceeded assuming no
	 * reshape — Discard, Read — were drained by the quiesce(true) and
	 * everything after this classifies against the armed frontier.)
	 */
	raid5_quiesce(mddev, false);

	/* Add some new drives, as many as will fit.
	 * We know there are enough to make the newly sized array work.
	 * Don't add devices if we are reducing the number of
	 * devices in the array.  This is because it is not possible
	 * to correctly record the "partially reconstructed" state of
	 * such devices during the reshape and confusion could result.
	 */
	if (mddev->delta_disks >= 0) {
		rdev_for_each(rdev, mddev)
			if (rdev->raid_disk < 0 &&
			    !test_bit(Faulty, &rdev->flags)) {
				if (raid5_add_disk(mddev, rdev) == 0) {
					if (rdev->raid_disk
					    >= conf->previous_raid_disks)
						set_bit(In_sync, &rdev->flags);
					else
						rdev->recovery_offset = 0;

					/* Failure here is OK */
					sysfs_link_rdev(mddev, rdev);
				}
			} else if (rdev->raid_disk >= conf->previous_raid_disks
				   && !test_bit(Faulty, &rdev->flags)) {
				/* This is a spare that was manually added */
				set_bit(In_sync, &rdev->flags);
			}

		/* When a reshape changes the number of devices,
		 * ->degraded is measured against the larger of the
		 * pre and post number of devices.
		 */
		spin_lock_irqsave(&conf->device_lock, flags);
		mddev->degraded = raid5_calc_degraded(conf);
		spin_unlock_irqrestore(&conf->device_lock, flags);
	}
	mddev->raid_disks = conf->raid_disks;
	mddev->reshape_position = conf->reshape_progress;
	set_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags);

	/*
	 * raidkm: invalidate the COW reshape journal on every member
	 * (including the just-added one) before the reshape arms.  The
	 * scratch zone below data_offset is never zeroed by userspace, so a
	 * stale journal from a previous array on the same devices could
	 * otherwise win jread() on recovery and fake a completed migration.
	 */
	if (is_raidkm(conf)) {
		struct raidkm_reshape_ctx ctx = {
			.jseq		= 0,
			.old_m		= conf->prev_m,
			.new_m		= conf->m,
			.old_raid_disks	= conf->previous_raid_disks,
			.new_raid_disks	= conf->raid_disks,
			.chunk_sectors	= conf->chunk_sectors,
			.scratch_rows	= conf->chunk_sectors / RAIDKM_PAGE_SECTORS,
		};

		if (raidkm_reshape_journal_init(conf, &ctx))
			pr_warn("md/raidkm:%s: failed to initialize the reshape journal on any member\n",
				mdname(mddev));
	}

	clear_bit(MD_RECOVERY_SYNC, &mddev->recovery);
	clear_bit(MD_RECOVERY_CHECK, &mddev->recovery);
	clear_bit(MD_RECOVERY_DONE, &mddev->recovery);
	set_bit(MD_RECOVERY_RESHAPE, &mddev->recovery);
	set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
	conf->reshape_checkpoint = jiffies;
	md_new_event();
	return 0;
}

/* This is called from the reshape thread and should make any
 * changes needed in 'conf'
 */
static void end_reshape(struct r5conf *conf)
{

	if (!test_bit(MD_RECOVERY_INTR, &conf->mddev->recovery)) {
		struct md_rdev *rdev;

		/*
		 * raidkm: retire the previous geometry SAFELY before the
		 * collapse below.  The raidkm EC accessors re-derive a
		 * stripe's geometry PER CALL, keyed on sh->disks ==
		 * conf->previous_raid_disks (raidkm_sh_prev) — collapsing
		 * previous_raid_disks with old-width stripes still in flight
		 * makes such a stripe match NEITHER geometry mid-handling,
		 * so the new-k EC tables get applied at the old width:
		 * transient wrong data/parity.  Observed as an intermittent
		 * fio verify EILSEQ at SHRINK finalize — the backward walk's
		 * final band is row 0, the hot low region, so live
		 * previous-width stripes at the collapse are all but
		 * guaranteed there (a forward reshape finishes at the cold
		 * array tail, which is why its gates never caught this).
		 * Order: publish reshape_progress = MaxSector FIRST (every
		 * new classification becomes NO_RESHAPE, so previous=1 is
		 * never chosen again), drain the in-flight previous-width
		 * stripes with a quiesce pulse — LEGAL here: end_reshape
		 * runs in the sync thread (raid5_sync_request's finish-up),
		 * never raid5d (that's raid5_finish_reshape; see the dcl
		 * finalize rule) — and only then collapse.  Stock raid5
		 * tolerates the old order because its stripes never
		 * re-derive geometry after init_stripe.
		 */
		if (is_raidkm(conf)) {
			spin_lock_irq(&conf->device_lock);
			conf->reshape_progress = MaxSector;
			spin_unlock_irq(&conf->device_lock);
			wake_up(&conf->wait_for_reshape);
			raid5_quiesce(conf->mddev, true);
			raid5_quiesce(conf->mddev, false);
		}

		spin_lock_irq(&conf->device_lock);
		conf->previous_raid_disks = conf->raid_disks;
		md_finish_reshape(conf->mddev);
		smp_wmb();
		conf->reshape_progress = MaxSector;
		conf->mddev->reshape_position = MaxSector;
		rdev_for_each(rdev, conf->mddev)
			if (rdev->raid_disk >= 0 &&
			    !test_bit(Journal, &rdev->flags) &&
			    !test_bit(In_sync, &rdev->flags))
				rdev->recovery_offset = MaxSector;
		spin_unlock_irq(&conf->device_lock);
		wake_up(&conf->wait_for_reshape);

		raidkm_update_row_limits(conf);
	}
}

/* This is called from the raid5d thread with mddev_lock held.
 * It makes config changes to the device.
 */
static void raid5_finish_reshape(struct mddev *mddev)
{
	struct r5conf *conf = mddev->private;
	struct md_rdev *rdev;

	if (!test_bit(MD_RECOVERY_INTR, &mddev->recovery)) {

		if (mddev->delta_disks <= 0) {
			int d;
			spin_lock_irq(&conf->device_lock);
			mddev->degraded = raid5_calc_degraded(conf);
			spin_unlock_irq(&conf->device_lock);
			for (d = conf->raid_disks ;
			     d < conf->raid_disks - mddev->delta_disks;
			     d++) {
				rdev = conf->disks[d].rdev;
				if (rdev)
					clear_bit(In_sync, &rdev->flags);
				rdev = conf->disks[d].replacement;
				if (rdev)
					clear_bit(In_sync, &rdev->flags);
			}
		}
		mddev->layout = conf->algorithm;
		mddev->chunk_sectors = conf->chunk_sectors;
		mddev->reshape_position = MaxSector;
		mddev->delta_disks = 0;
		mddev->reshape_backwards = 0;
		/*
		 * Declustered pool expansion: every row is migrated, so only the
		 * NEW map remains.  Persist it to the rkdcl block on all members
		 * (rkdcl_build_blk reads conf->dcl), drop the OLD map, and grow
		 * the array to the new capacity.  Skipped on an interrupted
		 * reshape (MD_RECOVERY_INTR) so prev_dcl survives for the resume.
		 */
		if (is_raidkm(conf) && conf->prev_dcl) {
			/*
			 * The geometry selectors (geom_for_row/for_chunk,
			 * raidkm_sh_dcl_prev) read prev_dcl lock-free, so the
			 * old map must be UNPUBLISHED before it is freed —
			 * and it must NOT be freed here at all.  We run in
			 * raid5d (md_check_recovery -> md_reap_sync_thread),
			 * so we cannot drain the readers first: quiescing
			 * from raid5d deadlocks against the very stripes only
			 * raid5d can complete.  Instead RETIRE the map —
			 * unpublish it and keep the allocation alive — so a
			 * reader that loaded the pointer just before the NULL
			 * dereferences valid (merely stale) memory and, in
			 * every selector, resolves to conf->dcl anyway: the
			 * row-keyed ones because the frontier is still at its
			 * end-of-migration value (so `row >= frontier` fails
			 * for every valid row), the stripe-keyed ones because
			 * a post-finalize stripe is built at the new width
			 * (so `sh->disks == prev->g` fails).  The retired map
			 * is freed by the next reshape's start, which quiesces
			 * from a safe (user) context, or at array stop.
			 * Only after the unpublish is the frontier reset to 0
			 * — the next reshape's start window relies on finding
			 * it there the moment it publishes the next prev_dcl.
			 */
			WARN_ON_ONCE(conf->dcl_retired);
			conf->dcl_retired = conf->prev_dcl;
			WRITE_ONCE(conf->prev_dcl, NULL);
			WRITE_ONCE(conf->reshape_frontier_row, 0);
			conf->previous_raid_disks = conf->raid_disks;
			if (raidkm_dcl_journal_write(conf, true))
				pr_warn("md/raid:%s: declustered: persisting the new geometry to the rkdcl block failed\n",
					mdname(mddev));
			md_set_array_sectors(mddev, raid5_size(mddev, 0, 0));
			/*
			 * md-core only refreshes the gendisk capacity after a
			 * reshape when delta_disks > 0 (md.c).  A spare-count
			 * reshape keeps N fixed (delta_disks == 0) yet changes
			 * ngroups, so the array size moves with no disk added or
			 * removed — expose it here ourselves.  set_capacity() is
			 * safe under the reconfig_mutex held across finish_reshape
			 * (unlike set_capacity_and_notify(), which md-core calls
			 * only after dropping the lock); a re-assemble would set it
			 * anyway, this just makes the new size live immediately.
			 */
			if (!mddev_is_dm(mddev) && mddev->gendisk)
				set_capacity(mddev->gendisk, mddev->array_sectors);
			set_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags);
			pr_info("md/raid:%s: declustered geometry reshape finished: %u groups/row, array now %llu sectors\n",
				mdname(mddev), conf->dcl->ngroups,
				(unsigned long long)mddev->array_sectors);
		}
		/*
		 * raidkm: the reshape is done — only the new geometry remains,
		 * so drop the previous-k EC tables.  (On an interrupted reshape
		 * this block is skipped and prev_ec_* stay live for the resume;
		 * they are freed at array stop in free_conf.)
		 */
		if (is_raidkm(conf)) {
			kfree(conf->prev_ec_a_matrix);
			kfree(conf->prev_ec_g_tbls_gfni);
			kfree(conf->prev_ec_g_tbls_base);
			conf->prev_ec_a_matrix = NULL;
			conf->prev_ec_g_tbls_gfni = NULL;
			conf->prev_ec_g_tbls_base = NULL;
			/* Only the new geometry remains; collapse prev_m back onto m
			 * (it differed only during an m-changing reshape) so a later
			 * reshape starts from a clean prev_m == m invariant.
			 * max_degraded was max(prev_m, m) for the duration — collapse
			 * it too (a no-op for add-parity where max == new m; the
			 * REMOVE-parity finalize is where it actually drops). */
			conf->prev_m = conf->m;
			conf->max_degraded = conf->m;
		}
	}
}

static void raid5_quiesce(struct mddev *mddev, int quiesce)
{
	struct r5conf *conf = mddev->private;

	if (quiesce) {
		/* stop all writes */
		lock_all_device_hash_locks_irq(conf);
		/* '2' tells resync/reshape to pause so that all
		 * active stripes can drain
		 */
		r5c_flush_cache(conf, INT_MAX);
		/* need a memory barrier to make sure read_one_chunk() sees
		 * quiesce started and reverts to slow (locked) path.
		 */
		smp_store_release(&conf->quiesce, 2);
		/* row writes too: their completion work still uses its
		 * context and conf after the stripes are released
		 * (raidkm_row_write_done) */
		wait_event_cmd(conf->wait_for_quiescent,
				    atomic_read(&conf->active_stripes) == 0 &&
				    atomic_read(&conf->active_aligned_reads) == 0 &&
				    atomic_read(&conf->row_writes) == 0,
				    unlock_all_device_hash_locks_irq(conf),
				    lock_all_device_hash_locks_irq(conf));
		conf->quiesce = 1;
		unlock_all_device_hash_locks_irq(conf);
		/* allow reshape to continue */
		wake_up(&conf->wait_for_reshape);
	} else {
		/* re-enable writes */
		lock_all_device_hash_locks_irq(conf);
		conf->quiesce = 0;
		wake_up(&conf->wait_for_quiescent);
		wake_up(&conf->wait_for_reshape);
		unlock_all_device_hash_locks_irq(conf);
	}
	log_quiesce(conf, quiesce);
}

/* md core's ->quiesce (stop, readonly, suspend, the reboot notifier):
 * with native CRCs, write them back while quiesced, so they are on disk
 * before md may write the superblock clean (__md_stop_writes quiesces
 * first and then forces the array clean), and close the open epoch: no
 * store can come before the quiesce ends.  At its end md may try the clean
 * mark again (raidkm_csum_epoch_kick).  raidkm's own quiesces (row and
 * declustered state changes) call raid5_quiesce() and skip this. */
static void raidkm_pers_quiesce(struct mddev *mddev, int quiesce)
{
	struct r5conf *conf = mddev->private;

	raid5_quiesce(mddev, quiesce);
	if (!conf || csum_test_no_hold || !conf->csum)
		return;
	if (quiesce) {
		raidkm_csum_writeback(conf, false);
		raidkm_csum_sync_close(conf);
		if (raidkm_csum_epoch_close(conf))
			set_bit(RAIDKM_CSUM_EPOCH_KICK, &conf->csum->epoch_flags);
	} else if (test_and_clear_bit(RAIDKM_CSUM_EPOCH_KICK,
				      &conf->csum->epoch_flags)) {
		raidkm_csum_epoch_kick(mddev);
	}
}

static void *raid45_takeover_raid0(struct mddev *mddev, int level)
{
	struct r0conf *raid0_conf = mddev->private;
	sector_t sectors;

	/* for raid0 takeover only one zone is supported */
	if (raid0_conf->nr_strip_zones > 1) {
		pr_warn("md/raid:%s: cannot takeover raid0 with more than one zone.\n",
			mdname(mddev));
		return ERR_PTR(-EINVAL);
	}

	sectors = raid0_conf->strip_zone[0].zone_end;
	sector_div(sectors, raid0_conf->strip_zone[0].nb_dev);
	mddev->dev_sectors = sectors;
	mddev->new_level = level;
	mddev->new_layout = ALGORITHM_PARITY_N;
	mddev->new_chunk_sectors = mddev->chunk_sectors;
	mddev->raid_disks += 1;
	mddev->delta_disks = 1;
	/* make sure it will be not marked as dirty */
	mddev->recovery_cp = MaxSector;

	return setup_conf(mddev);
}

static void *raid5_takeover_raid1(struct mddev *mddev)
{
	int chunksect;
	void *ret;

	if (mddev->raid_disks != 2 ||
	    mddev->degraded > 1)
		return ERR_PTR(-EINVAL);

	/* Should check if there are write-behind devices? */

	chunksect = 64*2; /* 64K by default */

	/* The array must be an exact multiple of chunksize */
	while (chunksect && (mddev->array_sectors & (chunksect-1)))
		chunksect >>= 1;

	if ((chunksect<<9) < RAID5_STRIPE_SIZE((struct r5conf *)mddev->private))
		/* array size does not allow a suitable chunk size */
		return ERR_PTR(-EINVAL);

	mddev->new_level = 5;
	mddev->new_layout = ALGORITHM_LEFT_SYMMETRIC;
	mddev->new_chunk_sectors = chunksect;

	ret = setup_conf(mddev);
	if (!IS_ERR(ret))
		mddev_clear_unsupported_flags(mddev,
			UNSUPPORTED_MDDEV_FLAGS);
	return ret;
}

static void *raid5_takeover_raid6(struct mddev *mddev)
{
	int new_layout;

	switch (mddev->layout) {
	case ALGORITHM_LEFT_ASYMMETRIC_6:
		new_layout = ALGORITHM_LEFT_ASYMMETRIC;
		break;
	case ALGORITHM_RIGHT_ASYMMETRIC_6:
		new_layout = ALGORITHM_RIGHT_ASYMMETRIC;
		break;
	case ALGORITHM_LEFT_SYMMETRIC_6:
		new_layout = ALGORITHM_LEFT_SYMMETRIC;
		break;
	case ALGORITHM_RIGHT_SYMMETRIC_6:
		new_layout = ALGORITHM_RIGHT_SYMMETRIC;
		break;
	case ALGORITHM_PARITY_0_6:
		new_layout = ALGORITHM_PARITY_0;
		break;
	case ALGORITHM_PARITY_N:
		new_layout = ALGORITHM_PARITY_N;
		break;
	default:
		return ERR_PTR(-EINVAL);
	}
	mddev->new_level = 5;
	mddev->new_layout = new_layout;
	mddev->delta_disks = -1;
	mddev->raid_disks -= 1;
	return setup_conf(mddev);
}

static int raid5_check_reshape(struct mddev *mddev)
{
	/* declustered v1: reshape is out of scope entirely */
	if (((struct r5conf *)mddev->private)->dcl)
		return -EOPNOTSUPP;
	/* For a 2-drive array, the layout and chunk size can be changed
	 * immediately as not restriping is needed.
	 * For larger arrays we record the new value - after validation
	 * to be used by a reshape pass.
	 */
	struct r5conf *conf = mddev->private;
	unsigned int new_chunk = mddev->new_chunk_sectors;

	if (mddev->new_layout >= 0 && !algorithm_valid_raid5(mddev->new_layout))
		return -EINVAL;
	if (new_chunk > 0) {
		if (!is_power_of_2(new_chunk))
			return -EINVAL;
		if (new_chunk < (PAGE_SIZE>>9))
			return -EINVAL;
		if (mddev->array_sectors & (new_chunk-1))
			/* not factor of array size */
			return -EINVAL;
	}

	/* They look valid */

	if (mddev->raid_disks == 2) {
		/* can make the change immediately */
		if (mddev->new_layout >= 0) {
			conf->algorithm = mddev->new_layout;
			mddev->layout = mddev->new_layout;
		}
		if (new_chunk > 0) {
			conf->chunk_sectors = new_chunk ;
			mddev->chunk_sectors = new_chunk;
		}
		set_bit(MD_SB_CHANGE_DEVS, &mddev->sb_flags);
		md_wakeup_thread(mddev->thread);
	}
	return check_reshape(mddev);
}

/*
 * raid_km redesign: reshape gate for level 71.  raidkm supports reshape for
 * disk-count (capacity / "add data disk") and chunk-size changes, plus the
 * single-parity add (m -> m+1) online reshape.  Constraints on a layout change
 * (mddev->layout packs m in the low byte and the PARITY_N/rotating bit):
 *   - the parity-placement bit is immutable (flipping it would remap every
 *     block under a geometry the reshape engine does not assume);
 *   - m may only INCREASE by exactly one per reshape (adding one parity disk).
 *     The before-region keeps m parities and the after-region m+1, with both
 *     EC table sets live (prev_ec_* / ec_*, selected per stripe by region);
 *     max_degraded tracks the larger m so the stripe cache is sized for both.
 *     A larger jump, an m decrease, or a placement flip is rejected.
 * Everything else (delta_disks / stripe-cache resize) is handled by the shared
 * check_reshape(), and relocation rides the layout-aware compute_sector().
 */
/* Every COW-staged reshape journals + stages bands in the scratch gap below
 * each member's data_offset (raidkm_scratch_io).  Require the headroom on
 * every member and require the staged band to fit the fixed-size zone, for
 * every entry point (mdadm sysfs as well as dm-raid, where a normally
 * created array has data_offset 0 and no gap at all), so the reshape fails
 * cleanly instead of the scratch I/O wrapping into live data. */
static int raidkm_reshape_check_scratch(struct mddev *mddev)
{
	struct md_rdev *rdev;

	rdev_for_each(rdev, mddev) {
		if (test_bit(Faulty, &rdev->flags))
			continue;
		if (rdev->data_offset < rdev->sb_start +
		    RAIDKM_RESHAPE_SCRATCH_SECTORS +
		    RAIDKM_RESHAPE_SB_MARGIN) {
			pr_warn("md/raid:%s: raidkm reshape needs %u sectors of scratch headroom below data_offset (%pg has data_offset %llu, sb_start %llu)\n",
				mdname(mddev),
				RAIDKM_RESHAPE_SCRATCH_SECTORS +
				RAIDKM_RESHAPE_SB_MARGIN,
				rdev->bdev,
				(unsigned long long)rdev->data_offset,
				(unsigned long long)rdev->sb_start);
			return -ENOSPC;
		}
	}

	/*
	 * The per-band staging area in the scratch zone holds the RJ_SLOTS
	 * journal pages followed by one chunk's worth of pages per member
	 * (raidkm_reshape_write_units writes at RJ_SLOTS + po pages).  The
	 * scratch zone is a fixed RAIDKM_RESHAPE_SCRATCH_SECTORS, so a chunk
	 * large enough to push the staged band past it would wrap up into the
	 * data region (data_offset and above) and corrupt live data.  Reject
	 * such a reshape rather than corrupt — the default 64 KiB through
	 * 256 KiB chunks fit; >= 512 KiB does not (with SCRATCH = 1024).
	 */
	if ((RAIDKM_RJ_SLOTS + mddev->chunk_sectors / RAIDKM_PAGE_SECTORS) *
	    RAIDKM_PAGE_SECTORS > RAIDKM_RESHAPE_SCRATCH_SECTORS) {
		pr_warn("md/raid:%s: raidkm reshape unsupported at chunk %u KiB: staged band needs %u scratch sectors but only %u are reserved\n",
			mdname(mddev), mddev->chunk_sectors / 2,
			(unsigned int)((RAIDKM_RJ_SLOTS +
				mddev->chunk_sectors / RAIDKM_PAGE_SECTORS) *
				RAIDKM_PAGE_SECTORS),
			RAIDKM_RESHAPE_SCRATCH_SECTORS);
		return -EINVAL;
	}
	return 0;
}

static int raidkm_check_reshape(struct mddev *mddev)
{
	unsigned int new_chunk = mddev->new_chunk_sectors;

	/* row map v1: a row is one chunk of every member, so any geometry
	 * change would move every row under the map */
	if (((struct r5conf *)mddev->private)->rowmap &&
	    (mddev->delta_disks ||
	     (mddev->new_layout >= 0 && mddev->new_layout != mddev->layout) ||
	     (new_chunk && new_chunk != mddev->chunk_sectors))) {
		pr_warn("md/raid:%s: row map: reshape not supported\n",
			mdname(mddev));
		return -EOPNOTSUPP;
	}

	if (mddev->new_layout >= 0 && mddev->new_layout != mddev->layout) {
		/*
		 * Declustered geometry reshapes (add-parity m+1, add-data k+1,
		 * spare-count s+/-1) change g/m/s in the layout word; the number of
		 * disks added is ngroups (one new column per group), not 1, and the
		 * DCL start path (raidkm_dcl_start_reshape) validates C1 and rebuilds
		 * the group EC.  Accept the layout-only stage (delta_disks == 0) like
		 * the classic path; the real setup runs when raid_disks bumps.
		 */
		if (raidkm_layout_is_dcl(mddev->new_layout)) {
			if (mddev->delta_disks == 0) {
				/* spare-count changes keep delta_disks == 0
				 * but still run the COW band engine — they
				 * need the scratch zone like any other kind
				 * (this early return used to skip the check). */
				return raidkm_reshape_check_scratch(mddev);
			}
		} else {
			int old_m = raidkm_layout_m(mddev->layout);
			int new_m = raidkm_layout_m(mddev->new_layout);
			bool old_rot = raidkm_layout_is_rotating(mddev->layout);
			bool new_rot = raidkm_layout_is_rotating(mddev->new_layout);

			/* classic m-changes: add-parity (m -> m+1, +1 disk)
			 * and REMOVE-parity (m -> m-1, -1 disk; k fixed, so
			 * every row maps to itself — the walk rides the
			 * backward COW driver; see remove-parity-design.md).
			 * ONLY the m field may move: the rotation kind is
			 * fixed, and a word that flips any other bit (e.g.
			 * dropping RAIDKM_LAYOUT_CSUM) would silently change
			 * an unrelated feature when finish_reshape persists
			 * it — reject it here (the dcl trigger has the same
			 * rule). */
			if ((mddev->new_layout ^ mddev->layout) &
			    ~RAIDKM_LAYOUT_M_MASK) {
				pr_warn("md/raid:%s: raidkm m-change may only move the parity count (layout %#x -> %#x flips non-m bits)\n",
					mdname(mddev), mddev->layout,
					mddev->new_layout);
				return -EINVAL;
			}
			if (old_rot != new_rot ||
			    (new_m != old_m + 1 && new_m != old_m - 1)) {
				pr_warn("md/raid:%s: raidkm reshape may only add or remove a single parity disk (m -> m±1) at a fixed parity placement\n",
					mdname(mddev));
				return -EINVAL;
			}
			if (new_m == old_m - 1 && new_m < 2) {
				pr_warn("md/raid:%s: raidkm remove-parity needs at least 2 remaining parities (m=%d)\n",
					mdname(mddev), old_m);
				return -EINVAL;
			}
			/* mdadm stages the new layout before moving raid_disks;
			 * accept the layout-only step, the raid_disks write re-enters
			 * with delta_disks == ±1 and does the real validation. */
			if (mddev->delta_disks == 0)
				return 0;
			if (mddev->delta_disks != (new_m > old_m ? 1 : -1)) {
				pr_warn("md/raid:%s: raidkm %s-parity must %s exactly one disk (delta_disks=%d)\n",
					mdname(mddev),
					new_m > old_m ? "add" : "remove",
					new_m > old_m ? "add" : "remove",
					mddev->delta_disks);
				return -EINVAL;
			}
		}
	}
	/*
	 * Shrink-data (delta_disks < 0): v1 removes exactly ONE data disk
	 * (k -> k-1, m and layout fixed) via a BACKWARD COW migration
	 * (raidkm_reshape_cow_shrink; see notes shrink-data-design.md).
	 * Declustered pool shrink is a separate, deferred feature.  The
	 * array-size-first precondition (data must already fit the smaller
	 * geometry) is enforced by raid5_start_reshape's raid5_size gate.
	 */
	if (mddev->delta_disks < 0) {
		struct r5conf *conf = mddev->private;

		if (conf && conf->dcl) {
			/* declustered pool shrink (backward COW): the one-group
			 * quantum and the array-size-first precondition are
			 * validated by the rk_dcl_reshape trigger and
			 * re-checked in raidkm_dcl_start_reshape (covering the
			 * raw-sysfs raid_disks path too).  v1 keeps the layout
			 * word fixed. */
			if (mddev->new_layout >= 0 &&
			    mddev->new_layout != mddev->layout) {
				pr_warn("md/raid:%s: declustered pool shrink cannot change the layout word\n",
					mdname(mddev));
				return -EINVAL;
			}
			goto scratch;
		}
		if (mddev->delta_disks != -1) {
			pr_warn("md/raid:%s: raidkm shrink removes exactly one data disk (delta_disks=%d)\n",
				mdname(mddev), mddev->delta_disks);
			return -EINVAL;
		}
		/* delta == -1 with the (already validated) m-1 layout word is
		 * REMOVE-PARITY, not shrink-data — k is fixed there, so the
		 * layout may (must) change.  Shrink-data itself keeps the
		 * layout word. */
		if (mddev->new_layout >= 0 &&
		    mddev->new_layout != mddev->layout &&
		    raidkm_layout_m(mddev->new_layout) !=
		    raidkm_layout_m(mddev->layout) - 1) {
			pr_warn("md/raid:%s: raidkm shrink cannot change the layout\n",
				mdname(mddev));
			return -EINVAL;
		}
	}
scratch:
	if (mddev->delta_disks != 0) {
		int err = raidkm_reshape_check_scratch(mddev);

		if (err)
			return err;
	}
	/*
	 * A disk-count change (grow-data) is now supported: the ISA-L EC matrix
	 * and tables are rebuilt for the new k in raid5_start_reshape (the old-k
	 * set is kept as prev_ec_* and selected per stripe by k for the duration
	 * of the reshape; see raidkm_a_matrix()/raidkm_g_*()), so reconstruction
	 * stays correct across the new geometry.
	 */
	if (new_chunk > 0) {
		if (!is_power_of_2(new_chunk))
			return -EINVAL;
		if (new_chunk < (PAGE_SIZE >> 9))
			return -EINVAL;
		if (mddev->array_sectors & (new_chunk - 1))
			/* not factor of array size */
			return -EINVAL;
	}
	return check_reshape(mddev);
}

static void *raid5_takeover(struct mddev *mddev)
{
	/* raid5 can take over:
	 *  raid0 - if there is only one strip zone - make it a raid4 layout
	 *  raid1 - if there are two drives.  We need to know the chunk size
	 *  raid4 - trivial - just use a raid4 layout.
	 *  raid6 - Providing it is a *_6 layout
	 */
	if (mddev->level == 0)
		return raid45_takeover_raid0(mddev, 5);
	if (mddev->level == 1)
		return raid5_takeover_raid1(mddev);
	if (mddev->level == 4) {
		mddev->new_layout = ALGORITHM_PARITY_N;
		mddev->new_level = 5;
		return setup_conf(mddev);
	}
	if (mddev->level == 6)
		return raid5_takeover_raid6(mddev);

	return ERR_PTR(-EINVAL);
}

static void *raid4_takeover(struct mddev *mddev)
{
	/* raid4 can take over:
	 *  raid0 - if there is only one strip zone
	 *  raid5 - if layout is right
	 */
	if (mddev->level == 0)
		return raid45_takeover_raid0(mddev, 4);
	if (mddev->level == 5 &&
	    mddev->layout == ALGORITHM_PARITY_N) {
		mddev->new_layout = 0;
		mddev->new_level = 4;
		return setup_conf(mddev);
	}
	return ERR_PTR(-EINVAL);
}

static struct md_personality raid_km_personality;

static void *raid6_takeover(struct mddev *mddev)
{
	/* Currently can only take over a raid5.  We map the
	 * personality to an equivalent raid6 personality
	 * with the Q block at the end.
	 *
	 * raid_km redesign note: takeover from stock raid5/6 is out of
	 * scope until the on-disk format and reshape paths are settled.
	 * The check below intentionally compares against ourselves so
	 * any current attempt to use takeover returns -EINVAL.
	 */
	int new_layout;

	if (mddev->pers != &raid_km_personality)
		return ERR_PTR(-EINVAL);
	if (mddev->degraded > 1)
		return ERR_PTR(-EINVAL);
	if (mddev->raid_disks > 253)
		return ERR_PTR(-EINVAL);
	if (mddev->raid_disks < 3)
		return ERR_PTR(-EINVAL);

	switch (mddev->layout) {
	case ALGORITHM_LEFT_ASYMMETRIC:
		new_layout = ALGORITHM_LEFT_ASYMMETRIC_6;
		break;
	case ALGORITHM_RIGHT_ASYMMETRIC:
		new_layout = ALGORITHM_RIGHT_ASYMMETRIC_6;
		break;
	case ALGORITHM_LEFT_SYMMETRIC:
		new_layout = ALGORITHM_LEFT_SYMMETRIC_6;
		break;
	case ALGORITHM_RIGHT_SYMMETRIC:
		new_layout = ALGORITHM_RIGHT_SYMMETRIC_6;
		break;
	case ALGORITHM_PARITY_0:
		new_layout = ALGORITHM_PARITY_0_6;
		break;
	case ALGORITHM_PARITY_N:
		new_layout = ALGORITHM_PARITY_N;
		break;
	default:
		return ERR_PTR(-EINVAL);
	}
	mddev->new_level = 6;
	mddev->new_layout = new_layout;
	mddev->delta_disks = 1;
	mddev->raid_disks += 1;
	return setup_conf(mddev);
}

static int raid5_change_consistency_policy(struct mddev *mddev, const char *buf)
{
	struct r5conf *conf;
	int err;

	err = mddev_suspend_and_lock(mddev);
	if (err)
		return err;
	conf = mddev->private;
	if (!conf) {
		mddev_unlock_and_resume(mddev);
		return -ENODEV;
	}

	if (strncmp(buf, "ppl", 3) == 0) {
		/* ppl only works with RAID 5 */
		if (!raid5_has_ppl(conf) && conf->level == 5) {
			err = log_init(conf, NULL, true);
			if (!err) {
				err = resize_stripes(conf, conf->pool_size);
				if (err)
					log_exit(conf);
			}
		} else
			err = -EINVAL;
	} else if (strncmp(buf, "resync", 6) == 0) {
		if (raid5_has_ppl(conf)) {
			log_exit(conf);
			err = resize_stripes(conf, conf->pool_size);
		} else if (test_bit(MD_HAS_JOURNAL, &conf->mddev->flags) &&
			   r5l_log_disk_error(conf)) {
			bool journal_dev_exists = false;
			struct md_rdev *rdev;

			rdev_for_each(rdev, mddev)
				if (test_bit(Journal, &rdev->flags)) {
					journal_dev_exists = true;
					break;
				}

			if (!journal_dev_exists)
				clear_bit(MD_HAS_JOURNAL, &mddev->flags);
			else  /* need remove journal device first */
				err = -EBUSY;
		} else
			err = -EINVAL;
	} else {
		err = -EINVAL;
	}

	if (!err)
		md_update_sb(mddev, 1);

	mddev_unlock_and_resume(mddev);

	return err;
}

static int raid5_start(struct mddev *mddev)
{
	struct r5conf *conf = mddev->private;

	raidkm_snap_start(conf);
	return r5l_start(conf->log);
}

/*
 * This is only used for dm-raid456, caller already frozen sync_thread, hence
 * if rehsape is still in progress, io that is waiting for reshape can never be
 * done now, hence wake up and handle those IO.
 */
static void raid5_prepare_suspend(struct mddev *mddev)
{
	struct r5conf *conf = mddev->private;

	wake_up(&conf->wait_for_reshape);
}

/*
 * raid_km redesign: a single personality at level 71.  Initially
 * uses the same raid5_* handlers as stock raid4/5/6 — the k+m
 * generalization (ISA-L encode/decode, m-way recovery, etc.) is
 * staged in over subsequent commits.  For this first commit the
 * behavior on m=2 should be identical to stock raid6.
 */
static struct md_personality raid_km_personality =
{
#ifdef RAIDKM_PERS_HAS_HEAD
	/* el9-style md_personality: identity lives in the embedded
	 * md_submodule_head (type/id/name/owner); the register shim in
	 * compat-rhel9.h passes &p->head. */
	.head = {
		.type	= MD_PERSONALITY,
		.id	= RAID_KM_LEVEL,
		.name	= "raidkm",
		.owner	= THIS_MODULE,
	},
#else
	.name		= "raidkm",
	.level		= RAID_KM_LEVEL,
	.owner		= THIS_MODULE,
#endif
	.make_request	= raid5_make_request,
#ifdef RAIDKM_MD_COUNTS_BITMAP
	.bitmap_sector	= raidkm_bitmap_sector,
#endif
	.run		= raid5_run,
	.start		= raid5_start,
	.free		= raid5_free,
	.status		= raid5_status,
	.error_handler	= raid5_error,
	.hot_add_disk	= raid5_add_disk,
	.hot_remove_disk= raid5_remove_disk,
	.spare_active	= raid5_spare_active,
	.sync_request	= raid5_sync_request,
	.resize		= raid5_resize,
	.size		= raid5_size,
	.check_reshape	= raidkm_check_reshape,
	.start_reshape  = raid5_start_reshape,
	.finish_reshape = raid5_finish_reshape,
	.quiesce	= raidkm_pers_quiesce,
	.takeover	= NULL,
	.change_consistency_policy = raid5_change_consistency_policy,
	.prepare_suspend = raid5_prepare_suspend,
};

#ifdef RAIDKM_CRC32C_LIB_ACCEL
static void raidkm_crc32c_init(void) { }
static void raidkm_crc32c_exit(void) { }
#else
/*
 * Keep the transform only if it computes what crc32c_le() does: seeds that
 * are and are not inverted, lengths across the drivers' byte, word and
 * folding (>= 512 B) paths, aligned and not.  A driver whose context is not
 * the bare CRC, or whose update is not the raw CRC from the seed, would
 * otherwise write CRCs no other kernel verifies.
 */
static bool raidkm_crc32c_selftest(struct crypto_shash *tfm)
{
	static const u32 seeds[] = { 0, ~0U, 0x12345678 };
	static const unsigned int lens[] = { 1, 7, 64, 513, 1000, 4096 };
	unsigned int s, l, o, i;
	bool ok = true;
	u8 *buf;

	if (crypto_shash_descsize(tfm) != sizeof(u32))
		return false;
	buf = kmalloc(4096 + 1, GFP_KERNEL);
	if (!buf)
		return false;
	for (i = 0; i < 4096 + 1; i++)
		buf[i] = i * 131 + (i >> 8);
	for (s = 0; s < ARRAY_SIZE(seeds) && ok; s++)
		for (l = 0; l < ARRAY_SIZE(lens) && ok; l++)
			for (o = 0; o < 2 && ok; o++)
				ok = raidkm_crc32c(seeds[s], buf + o, lens[l]) ==
				     crc32c_le(seeds[s], buf + o, lens[l]);
	kfree(buf);
	return ok;
}

static void raidkm_crc32c_init(void)
{
	struct crypto_shash *tfm;

	/* insmod skips MODULE_SOFTDEP: load the arch driver (crc32c-intel)
	 * now, or the allocation gets the built-in crc32c-generic for good */
	request_module("crypto-crc32c");
	tfm = crypto_alloc_shash("crc32c", 0, 0);
	if (IS_ERR(tfm)) {
		pr_warn("md/raidkm: no crc32c transform (%ld); native checksums use crc32c_le()\n",
			PTR_ERR(tfm));
		return;
	}
	raidkm_crc32c_tfm = tfm;
	if (!raidkm_crc32c_selftest(tfm)) {
		pr_warn("md/raidkm: %s disagrees with crc32c_le(); native checksums use crc32c_le()\n",
			crypto_shash_driver_name(tfm));
		raidkm_crc32c_tfm = NULL;
		crypto_free_shash(tfm);
		return;
	}
	pr_info("md/raidkm: native checksums use %s\n",
		crypto_shash_driver_name(tfm));
}

static void raidkm_crc32c_exit(void)
{
	if (raidkm_crc32c_tfm)
		crypto_free_shash(raidkm_crc32c_tfm);
	raidkm_crc32c_tfm = NULL;
}
#endif

static int __init raid5_init(void)
{
	int ret;

	raidkm_crc32c_init();
	raid5_wq = alloc_workqueue("raidkmwq",
		WQ_UNBOUND|WQ_MEM_RECLAIM|WQ_CPU_INTENSIVE|WQ_SYSFS, 0);
	if (!raid5_wq) {
		raidkm_crc32c_exit();
		return -ENOMEM;
	}
	raidkm_row_wq = alloc_workqueue("raidkm_row",
		WQ_UNBOUND|WQ_MEM_RECLAIM|WQ_CPU_INTENSIVE|WQ_SYSFS, 0);
	if (!raidkm_row_wq) {
		destroy_workqueue(raid5_wq);
		raidkm_crc32c_exit();
		return -ENOMEM;
	}

	ret = cpuhp_setup_state_multi(CPUHP_BP_PREPARE_DYN,
				      "md/raidkm:prepare",
				      raid456_cpu_up_prepare,
				      raid456_cpu_dead);
	if (ret < 0) {
		destroy_workqueue(raidkm_row_wq);
		destroy_workqueue(raid5_wq);
		raidkm_crc32c_exit();
		return ret;
	}
	raid_km_cpuhp_state = ret;
	register_md_personality(&raid_km_personality);
	return 0;
}

static void raid5_exit(void)
{
	unregister_md_personality(&raid_km_personality);
	cpuhp_remove_multi_state(raid_km_cpuhp_state);
	destroy_workqueue(raidkm_row_wq);
	destroy_workqueue(raid5_wq);
	raidkm_crc32c_exit();
}

module_init(raid5_init);
module_exit(raid5_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("raidkm — k+m Reed-Solomon md personality (fork of raid5.c)");
MODULE_ALIAS("md-personality-71");
MODULE_ALIAS("md-raidkm");
MODULE_ALIAS("md-level-71");
#ifndef RAIDKM_CRC32C_LIB_ACCEL
/* the best crc32c driver (crc32c-intel) loaded before raidkm_crc32c_init() */
MODULE_SOFTDEP("pre: crc32c");
#endif
