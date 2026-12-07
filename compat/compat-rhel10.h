/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Compatibility shims for building the raidkm md sources against the RHEL 10.2
 * and 10.3 kernels (6.12.0-211.x.el10_2, 6.12.0-264.x.el10_3), the curated base
 * fetched from the distro kernel SRPM (drivers/md + lib/raid6).  The 10.3 md
 * core differences are switched on by RHEL_MINOR at the end of this file.
 *
 * The curated Rocky 10.2 base ships the *real* md submodule source (unlike the
 * old fork, which hand-reverse-engineered a flat struct md_personality from a
 * binary): struct md_personality embeds struct md_submodule_head (type/id/name/
 * owner) — matching enum md_submodule_type (MD_PERSONALITY) and ID_RAID{4,5,6} —
 * and only register_md_submodule(struct md_submodule_head *) exists (like el9
 * and ubuntu2604, not a flat register_md_personality rename).  raid_km.c
 * initializes the head under RAIDKM_PERS_HAS_HEAD; the register shims below pass
 * &p->head.
 *
 * RHEL 10 also removed the md_cluster_ops global pointer; cluster operations are
 * now internal to md-mod.  Stub it out for builds that don't need cluster
 * support (raid456, raid0).
 */
#ifndef MD_COMPAT_RHEL10_H
#define MD_COMPAT_RHEL10_H

#define RAIDKM_TARGET_RHEL10 1
#define RAIDKM_PERS_HAS_HEAD 1

#define register_md_personality(p)	register_md_submodule(&(p)->head)
#define unregister_md_personality(p)	unregister_md_submodule(&(p)->head)

/*
 * bitmap write tracking: md core counts each write bio (md_clone_bio ->
 * pers->bitmap_sector -> start/end write in md_end_clone_io); raidkm maps it
 * to member rows (raidkm_bitmap_sector) and keeps no count of its own.
 */
#define RAIDKM_MD_COUNTS_BITMAP	1

/*
 * Plan A's bitmap holds (raidkm_csum_bmh_*) take and release a chunk's count
 * directly; md core counts the writes themselves (RAIDKM_MD_COUNTS_BITMAP).
 */
#define raidkm_bitmap_startwrite(mddev, off, sects)			\
	(mddev)->bitmap_ops->start_write((mddev), (off), (sects))
#define raidkm_bitmap_endwrite(mddev, off, sects, ok)			\
	(mddev)->bitmap_ops->end_write((mddev), (off), (sects))

/*
 * mddev->recovery_active: the md core that runs is the kernel's builtin one
 * (CONFIG_BLK_DEV_MD=y; the fork's md.c is never built), and there it is a
 * 4-byte atomic_t at 608 followed by 4 bytes of padding (recovery_wait at
 * 616; vmlinux BTF of 6.12.0-211.74.1.el10_2), which md_do_sync() and
 * md_done_sync() update with 32-bit atomics.  The fork's md.h declares it
 * atomic64_t (port fix #6, written when raidkm never touched the field), so
 * add to the 4 bytes md core uses: an atomic64_add carried into the padding
 * whenever md core had taken the word below zero first, and gave md core the
 * right value only because x86 and arm64 are little-endian.
 * check-mddev-abi.sh pins the width at 4.  The declustered sync-credit
 * accounting goes through this shim so raid_km.c stays single-source.
 */
#define raidkm_recovery_active_add(mddev, sectors)			\
	atomic_add((sectors), (atomic_t *)&(mddev)->recovery_active)
#define raidkm_recovery_active_read(mddev)				\
	atomic_read((atomic_t *)&(mddev)->recovery_active)

/*
 * RHEL 10.2 removed md_sync_acct(): the per-disk sync_io accounting it fed was
 * dropped from md core (stock 10.2 raid5.c makes no such call).  No-op it.
 */
#define md_sync_acct(bdev, nr_sectors)	do { } while (0)

/*
 * RHEL 10.2 renamed mddev->recovery_cp to mddev->resync_offset (md.h uses the
 * new name only, so this object-like macro rewrites raid_km.c's ->recovery_cp
 * accesses without touching md.h).
 */
#define recovery_cp			resync_offset

/*
 * RHEL 10.2 struct md_personality leads with an embedded struct
 * md_submodule_head { enum md_submodule_type type; enum md_submodule_id id;
 * const char *name; struct module *owner; } (the real distro source), followed
 * by the make_request/run/.../bitmap_sector function-pointer slots.  raid_km.c
 * initializes .head under RAIDKM_PERS_HAS_HEAD (.type = MD_PERSONALITY, .id =
 * RAID_KM_LEVEL) and the register shims above pass &p->head; the flat
 * .name/.level path is compiled out.
 */

/*
 * md_done_sync() keeps its 3-arg (ok) form and the recovery_disabled retry-gate
 * is still present on RHEL 10.2, so those helpers forward natively.  RHEL 10.2
 * did backport the upstream bitmap_ops->resize() that dropped its trailing
 * `init` bool, so the resize shim passes 3 args (compat-ubuntu2604.h matches).
 */
#define raidkm_md_done_sync(mddev, sectors, ok)				\
	md_done_sync((mddev), (sectors), (ok))
#define raidkm_bitmap_resize(mddev, blocks, chunksize, init)		\
	(mddev)->bitmap_ops->resize((mddev), (blocks), (chunksize))
#define raidkm_recovery_disabled_snapshot(conf, mddev)			\
	((conf)->recovery_disabled = (mddev)->recovery_disabled)
#define raidkm_recovery_disabled_init(conf, mddev)			\
	((conf)->recovery_disabled = (mddev)->recovery_disabled - 1)
#define raidkm_recovery_can_remove(mddev, conf)				\
	((mddev)->recovery_disabled != (conf)->recovery_disabled)
#define raidkm_recovery_add_busy(mddev, conf)				\
	((mddev)->recovery_disabled == (conf)->recovery_disabled)

/*
 * RHEL 10.3 (6.12.0-264.x.el10_3) rebased md core onto a later upstream; the
 * builtin struct mddev keeps the 10.2 layout (kABI: size 2080, the pinned
 * offsets unchanged; vmlinux BTF of 6.12.0-264.16.1.el10_3), so the target,
 * these shims and check-mddev-abi.sh stay rhel10.  What raid_km.c follows,
 * as stock RHEL 10.3 raid5 does:
 *   - md_free_cloned_bio() is gone: a bio handed back for a retry across an
 *     interrupted reshape ends its clone with a completion in bi_private
 *     (md_end_clone_io() then leaves the original to md).
 *   - dm-raid marks a suspend with MD_DM_SUSPENDING; only then does a dm bio
 *     across an interrupted reshape go back (dm requeues it), otherwise it
 *     waits.
 *   - mddev->logical_block_size (1.x superblock, md/logical_block_size)
 *     seeds the queue's logical block size.
 *   - fail_last_dev / serialize_policy became mddev->flags bits, which
 *     raid5 lists as unsupported.
 * Not followed: 10.3's lockless bitmap (llbitmap: blocks_synced, lazy
 * recovery) -- CONFIG_MD_LLBITMAP is not set in the RHEL 10.3 kernel, so
 * md/bitmap_type cannot select it.  10.3 has mddev->bitmap_id, so raid_km.c
 * refuses to run on llbitmap anyway (RAIDKM_MD_BITMAP_ID), as it does on
 * Ubuntu 26.04, where it is built.
 */
#include <linux/version.h>
#if defined(RHEL_MINOR) && RHEL_MINOR >= 3
#define RAIDKM_MD_RESHAPE_COMPLETION	1
#define RAIDKM_MD_DM_SUSPENDING		1
#define RAIDKM_MD_LBS			1
#define RAIDKM_MD_FLAG_BITS		1
#define RAIDKM_MD_BITMAP_ID		1
#endif

#endif /* MD_COMPAT_RHEL10_H */
