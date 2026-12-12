// SPDX-License-Identifier: GPL-2.0
/*
 * wakelat - latency-sensitive periodic task (the benchmark's HIGH workload).
 *
 *   wakelat -c WORK_US                      calibrate: print loop iterations for WORK_US
 *   wakelat -d SECS -p PERIOD_US -n ITERS [-W WARMUP_SECS] [-R ROTATE_MS]   run
 *
 * The first WARMUP_SECS are run but not recorded (e.g. while an agent has not
 * classified this process yet). The 10 worst wake-ups are listed with their
 * time since start, so a tail can be traced to when it happened.
 *
 * -R ROTATE_MS: every ROTATE_MS, move to the next CPU of the initial affinity
 * mask (round robin, via sched_setaffinity). Makes "which vCPU matters" change
 * over time, like a migrating thread. *
 * Every PERIOD_US it sleeps until an absolute deadline (clock_nanosleep), then
 * does ITERS iterations of fixed work. Per period it records:
 *   wake     = time woken - deadline            (scheduling delay to start)
 *   response = time work done - deadline        (includes preemption during work)
 * Prints percentiles and a machine-readable RESULT line (microseconds).
 */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_US 200000			/* histogram range: 200 ms, 1 us buckets */

static unsigned *hist_wake, *hist_resp;
static unsigned long n;

static long long now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void work(unsigned long iters)
{
	volatile unsigned long x = 0;

	for (unsigned long i = 0; i < iters; i++)
		x += i;
}

static void record(unsigned *h, long long ns)
{
	long us = ns / 1000;

	h[us < 0 ? 0 : us >= MAX_US ? MAX_US : us]++;
}

static long pct(unsigned *h, double p)
{
	unsigned long want = (unsigned long)(p * n), acc = 0;

	if (!n)
		return 0;
	for (long i = 0; i <= MAX_US; i++) {
		acc += h[i];
		if (acc > want)
			return i;
	}
	return MAX_US;
}

static long maxv(unsigned *h)
{
	for (long i = MAX_US; i >= 0; i--)
		if (h[i])
			return i;
	return 0;
}

int main(int argc, char **argv)
{
	long period_us = 2000, cal_us = 0;
	double warmup = 0, rotate_ms = 0;
	unsigned long iters = 0;
	double secs = 10;
	int opt;

	while ((opt = getopt(argc, argv, "c:d:p:n:W:R:")) != -1) {
		switch (opt) {
		case 'c': cal_us = atol(optarg); break;
		case 'd': secs = atof(optarg); break;
		case 'p': period_us = atol(optarg); break;
		case 'n': iters = strtoul(optarg, NULL, 0); break;
		case 'W': warmup = atof(optarg); break;
		case 'R': rotate_ms = atof(optarg); break;
		default:
			fprintf(stderr, "usage: wakelat -c WORK_US | -d SECS -p PERIOD_US -n ITERS [-W WARMUP_SECS] [-R ROTATE_MS]\n");
			return 2;
		}
	}

	if (cal_us) {
		/* Best of 50 tries of 1M iterations: assume the fastest is unpreempted. */
		long long best = -1;

		for (int i = 0; i < 50; i++) {
			long long t0 = now_ns();

			work(1000000);
			t0 = now_ns() - t0;
			if (best < 0 || t0 < best)
				best = t0;
		}
		printf("%lu\n", (unsigned long)(1000000.0 * cal_us * 1000 / best));
		return 0;
	}

	hist_wake = calloc(MAX_US + 1, sizeof(*hist_wake));
	hist_resp = calloc(MAX_US + 1, sizeof(*hist_resp));
	long long start = now_ns(), period = period_us * 1000LL, end = start + (long long)(secs * 1e9);
	long long rec_from = start + (long long)(warmup * 1e9);
	long long deadline = start + period, sum_wake = 0, sum_resp = 0;
	unsigned long missed = 0;
	struct { long long lat, at; } worst[10] = { { 0, 0 } };
	int cpus[CPU_SETSIZE], nr_cpus = 0, cur_cpu = 0;
	unsigned long rotations = 0;
	long long next_rotate = 0, last_move = start;
	/* late (>1 ms) wake-ups by time since the last move: <10 ms, 10-50 ms, later */
	unsigned long late_after_move[3] = { 0, 0, 0 }, wake_after_move[3] = { 0, 0, 0 };

	if (rotate_ms > 0) {
		cpu_set_t set;

		sched_getaffinity(0, sizeof(set), &set);
		for (int c = 0; c < CPU_SETSIZE; c++)
			if (CPU_ISSET(c, &set))
				cpus[nr_cpus++] = c;
		next_rotate = start + (long long)(rotate_ms * 1e6);
	}

	while (deadline < end) {
		struct timespec ts = { deadline / 1000000000LL, deadline % 1000000000LL };
		long long woke, done;

		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
		woke = now_ns();
		if (nr_cpus > 1 && woke >= next_rotate) {	/* move after measuring this wake-up */
			cpu_set_t one;

			cur_cpu = (cur_cpu + 1) % nr_cpus;
			CPU_ZERO(&one);
			CPU_SET(cpus[cur_cpu], &one);
			sched_setaffinity(0, sizeof(one), &one);
			rotations++;
			last_move = now_ns();
			next_rotate += (long long)(rotate_ms * 1e6);
		}
		work(iters);
		done = now_ns();
		if (deadline < rec_from) {			/* warm-up: run, don't record */
			deadline += period;
			if (deadline < done)
				deadline += ((done - deadline) / period + 1) * period;
			continue;
		}
		if (woke - deadline > worst[9].lat) {		/* keep the 10 worst, sorted */
			int i = 9;

			while (i > 0 && worst[i - 1].lat < woke - deadline) {
				worst[i] = worst[i - 1];
				i--;
			}
			worst[i].lat = woke - deadline;
			worst[i].at = deadline - start;
		}
		record(hist_wake, woke - deadline);
		if (nr_cpus > 1) {
			long long since = deadline - last_move;
			int b = since < 10000000LL ? 0 : since < 50000000LL ? 1 : 2;

			wake_after_move[b]++;
			if (woke - deadline > 1000000LL)
				late_after_move[b]++;
		}
		record(hist_resp, done - deadline);
		sum_wake += woke - deadline;
		sum_resp += done - deadline;
		n++;
		deadline += period;
		if (deadline < done) {			/* overran: skip missed periods */
			missed += (done - deadline) / period + 1;
			deadline += ((done - deadline) / period + 1) * period;
		}
	}

	printf("wakelat: %lu periods, %lu missed, period %ld us, work %lu iters, warm-up %.1f s (not recorded)",
	       n, missed, period_us, iters, warmup);
	if (rotate_ms > 0)
		printf(", rotated %lu times over %d CPUs every %.0f ms", rotations, nr_cpus, rotate_ms);
	printf("\n");
	printf("  wake     p50 %ld  p90 %ld  p99 %ld  p99.9 %ld  max %ld  mean %.1f us\n",
	       pct(hist_wake, .5), pct(hist_wake, .9), pct(hist_wake, .99), pct(hist_wake, .999),
	       maxv(hist_wake), n ? sum_wake / 1e3 / n : 0);
	printf("  response p50 %ld  p90 %ld  p99 %ld  p99.9 %ld  max %ld  mean %.1f us\n",
	       pct(hist_resp, .5), pct(hist_resp, .9), pct(hist_resp, .99), pct(hist_resp, .999),
	       maxv(hist_resp), n ? sum_resp / 1e3 / n : 0);
	if (rotate_ms > 0)
		printf("  late (>1 ms) wake-ups by time since last move: <10 ms %lu/%lu, 10-50 ms %lu/%lu, >50 ms %lu/%lu\n",
		       late_after_move[0], wake_after_move[0], late_after_move[1], wake_after_move[1],
		       late_after_move[2], wake_after_move[2]);
	printf("  worst wake-ups (us @ s since start):");
	for (int i = 0; i < 10 && worst[i].lat; i++)
		printf(" %lld@%.2f", worst[i].lat / 1000, worst[i].at / 1e9);
	printf("\n");
	printf("RESULT n=%lu missed=%lu wake_p50=%ld wake_p99=%ld wake_p999=%ld wake_max=%ld "
	       "resp_p50=%ld resp_p99=%ld resp_p999=%ld resp_max=%ld\n",
	       n, missed, pct(hist_wake, .5), pct(hist_wake, .99), pct(hist_wake, .999),
	       maxv(hist_wake), pct(hist_resp, .5), pct(hist_resp, .99), pct(hist_resp, .999),
	       maxv(hist_resp));
	return 0;
}
