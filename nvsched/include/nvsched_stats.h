/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nvsched_stats.h - wait-time instrumentation shared by the BPF schedulers and
 * the agents.
 *
 * "Wait" = time from being queued (enqueue or direct insert) to running.
 *
 * Histogram buckets are log-linear: exact microseconds below 4 us, then 4
 * buckets per power of two (each spans at most +25%). The last bucket starts at
 * 2^32 us and is open-ended.
 *
 * Long-wait events only cover CPUs 0..WAIT_SNAP_CPUS-1 ("on N allowed CPUs"
 * counts only those). Fine for the 8-CPU test host; raise it for bigger hosts.
 */
#ifndef __NVSCHED_STATS_H
#define __NVSCHED_STATS_H

#define WAIT_BUCKETS	128	/* power of two: BPF masks indices with it */
#define WAIT_SNAP_CPUS	8	/* CPUs whose per-class run time is snapshotted */

/* Emitted for every wait >= long_wait_ns. */
struct nvsched_wait_event {
	unsigned long long ts;		/* CLOCK_MONOTONIC (bpf_ktime_get_ns) when it ran */
	unsigned long long wait_ns;
	unsigned int pid, tgid;
	unsigned int cls;		/* class it was queued with */
	int cpu;			/* CPU it finally ran on */
	unsigned int nr_cpus;		/* allowed CPUs among the first WAIT_SNAP_CPUS */
	unsigned int idx;		/* host: vCPU index (~0 if none); guest: ~0 */
	/*
	 * Run time of our tasks on the allowed CPUs during the wait, by the class
	 * they ran at. [VS_IDLE] = a host vCPU running while its guest was idle.
	 */
	unsigned long long ns_by_class[4];
	/* wait_ns * nr_cpus: CPU time available on those CPUs during the wait. */
	unsigned long long avail_ns;
};

/* Bucket for a wait of us microseconds. */
static inline unsigned int wait_bucket_us(unsigned long long us)
{
	unsigned int msb = 0, b;
	unsigned long long v = us;

	if (us < 4)
		return us;
	/* msb = floor(log2(us)), us >= 4 so msb >= 2 */
	if (v >> 32) { msb += 32; v >>= 32; }
	if (v >> 16) { msb += 16; v >>= 16; }
	if (v >> 8)  { msb += 8;  v >>= 8; }
	if (v >> 4)  { msb += 4;  v >>= 4; }
	if (v >> 2)  { msb += 2;  v >>= 2; }
	if (v >> 1)  { msb += 1; }
	b = 4 + (msb - 2) * 4 + ((us >> (msb - 2)) & 3);
	return b < WAIT_BUCKETS ? b : WAIT_BUCKETS - 1;
}

/* Lower bound (us) of bucket b: inverse of wait_bucket_us. */
static inline unsigned long long wait_bucket_lo_us(unsigned int b)
{
	unsigned int msb, sub;

	if (b < 4)
		return b;
	msb = (b - 4) / 4 + 2;
	sub = (b - 4) % 4;
	return (1ULL << msb) + ((unsigned long long)sub << (msb - 2));
}

#endif /* __NVSCHED_STATS_H */
