/* SPDX-License-Identifier: GPL-2.0 */
/*
 * raidkm intent log: one small entry per write or discard bio on the log
 * devices, durable before the bio's member writes go out.  A dirty start
 * lists and settles the stripes of the live entries, so it may miss m
 * members (raid_km-intent.c).
 */
#ifndef _RAID_KM_INTENT_H
#define _RAID_KM_INTENT_H

struct mddev;
struct r5conf;
struct stripe_head;
struct rk_il;

int raidkm_il_init(struct r5conf *conf);
void raidkm_il_free(struct r5conf *conf);
void raidkm_il_start_done(struct mddev *mddev, bool ok);
u64 raidkm_il_note(struct r5conf *conf, sector_t sector, unsigned int sectors);
void raidkm_il_wait(struct r5conf *conf, u64 seq);
bool raidkm_il_dead(struct r5conf *conf);
void raidkm_il_track(struct r5conf *conf, struct bio *bio, u64 seq);
u64 raidkm_il_durable(struct r5conf *conf);
void raidkm_il_count_park(struct r5conf *conf);
bool raidkm_il_start_ok(struct r5conf *conf);
void raidkm_il_resynced(struct r5conf *conf);
unsigned long raidkm_il_live(struct r5conf *conf, unsigned long i,
			     sector_t *sector, unsigned int *sectors);
void raidkm_il_live_done(struct r5conf *conf);
int raidkm_il_list(struct r5conf *conf);	/* raid_km.c */

/* raise sh->il_seq to @seq (never lowers: seqs only grow) */
static inline void raidkm_il_stripe_note(u64 *slot, u64 seq)
{
	u64 o = READ_ONCE(*slot);

	while (o < seq) {
		u64 c = cmpxchg64(slot, o, seq);

		if (c == o)
			break;
		o = c;
	}
}

#endif
