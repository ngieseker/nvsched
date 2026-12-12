/* SPDX-License-Identifier: GPL-2.0 */
/* Userspace side of the wait instrumentation: percentiles and event printing. */
#ifndef __NVSCHED_WAITSTATS_H
#define __NVSCHED_WAITSTATS_H

#include <stdio.h>
#include "nvsched_shm.h"
#include "nvsched_stats.h"

/* Upper bound (us) of bucket b: the next bucket's lower bound. */
static inline double wait_bucket_hi_us(unsigned int b)
{
	return b + 1 < WAIT_BUCKETS ? (double)wait_bucket_lo_us(b + 1) : 1e9;
}

/* Percentile p (0..1) of a histogram, as the upper bound of its bucket (us). */
static inline double wait_pct_us(const unsigned long long *h, double p)
{
	unsigned long long n = 0, acc = 0, want;

	for (int b = 0; b < WAIT_BUCKETS; b++)
		n += h[b];
	if (!n)
		return 0;
	want = (unsigned long long)(p * n);
	for (int b = 0; b < WAIT_BUCKETS; b++) {
		acc += h[b];
		if (acc > want)
			return wait_bucket_hi_us(b);
	}
	return wait_bucket_hi_us(WAIT_BUCKETS - 1);
}

static inline void wait_hist_line(FILE *f, const char *label, const unsigned long long *h)
{
	/* Thresholds are bucket boundaries, so the counts are exact: 1024, 3072, 10240 us. */
	unsigned long long n = 0, over1 = 0, over3 = 0, over10 = 0;
	int maxb = -1;

	for (int b = 0; b < WAIT_BUCKETS; b++) {
		n += h[b];
		if (h[b])
			maxb = b;
		if (wait_bucket_lo_us(b) >= 1024)
			over1 += h[b];
		if (wait_bucket_lo_us(b) >= 3072)
			over3 += h[b];
		if (wait_bucket_lo_us(b) >= 10240)
			over10 += h[b];
	}
	if (!n)
		return;
	fprintf(f, "  %-22s n=%-8llu p50<=%-7.0f p99<=%-7.0f p99.9<=%-7.0f max<%-7.0f us"
		"  >=1.02ms %llu  >=3.07ms %llu  >=10.2ms %llu\n", label, n,
		wait_pct_us(h, .5), wait_pct_us(h, .99), wait_pct_us(h, .999),
		maxb >= 0 ? wait_bucket_hi_us(maxb) : 0, over1, over3, over10);
}

/*
 * "on 2 allowed CPU(s) meanwhile: HIGH 1.2 NORMAL 3.4 LOW 0.1 guest-idle 0.5 ms,
 *  non-ext/idle 5.6 of 10.8 ms" (guest-idle: a host vCPU ran while its guest
 *  reported IDLE, e.g. halt-polling; non-ext/idle: not our tasks at all)
 */
static inline void wait_event_tail(FILE *f, const struct nvsched_wait_event *e)
{
	unsigned long long ours = 0;

	for (int c = VS_IDLE; c < VS_NR_CLASSES; c++)
		ours += e->ns_by_class[c];
	fprintf(f, "on %u allowed CPU(s) meanwhile: HIGH %.2f NORMAL %.2f LOW %.2f "
		"guest-idle %.2f ms, non-ext/idle %.2f of %.2f ms\n", e->nr_cpus,
		e->ns_by_class[VS_HIGH] / 1e6, e->ns_by_class[VS_NORMAL] / 1e6,
		e->ns_by_class[VS_LOW] / 1e6, e->ns_by_class[VS_IDLE] / 1e6,
		e->avail_ns > ours ? (e->avail_ns - ours) / 1e6 : 0.0, e->avail_ns / 1e6);
}

/* "[sec.usec]" of an event's CLOCK_MONOTONIC timestamp. */
static inline void wait_event_stamp(FILE *f, const struct nvsched_wait_event *e)
{
	fprintf(f, "[%llu.%06llu] ", e->ts / 1000000000ULL, e->ts % 1000000000ULL / 1000);
}

#endif /* __NVSCHED_WAITSTATS_H */
