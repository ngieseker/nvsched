// SPDX-License-Identifier: GPL-2.0
/*
 * slotchurn - scaling test for the host side of the slot channel, without VMs.
 *
 *   slotchurn -r RATE -t SECS -a AGENT_PID [-c CPU] [-m CPU] [-D] REGION:NVCPUS ...
 *
 * Plays the guest agents of several VMs at once:
 *   - initializes each region (header, nr_vcpus, default NORMAL),
 *   - bumps every region's heartbeat every 500 us (like guest_agent),
 *   - changes slot words at RATE changes/s per slot, spread evenly over all slots.
 * A monitor thread reads host_agent's copies (vcpu_word[] in the nvsched_host .bss
 * map, found by id and mmapped read-only) and measures write -> copy lag, i.e. how
 * long until the host scheduler can see a class change. seq encodes the slot
 * (seq % 1024 = global slot id), so no tid -> idx mapping is needed.
 * Also reports host_agent's CPU use over the measured window (schedstat).
 *
 *   -c CPU   pin the churn thread       -m CPU   pin the monitor thread
 *   -D       dry run: monitor reads the region words directly (no host_agent,
 *            no root); checks rates and bookkeeping, lag is ~0 by construction
 *
 * Prints: SCALE slots=S rate=R writes=W seen=X lag_us p50/p99/p99.9/max agent_cpu=P%
 * Needs root (BPF map by id) unless -D.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <scx/common.h>
#include "nvsched_shm.h"
#include "region.h"
#include "nvsched_host.bpf.skel.h"	/* struct nvsched_host__bss layout */

#define MAX_SLOTS	1024		/* seq % 1024 = slot id */
#define RING		16
#define MAX_REGIONS	64
#define HIST_US		200000

struct reg {
	struct nvsched_region *r;
	int nv, base;
};

static struct reg regs[MAX_REGIONS];
static int nreg, nslots;
static _Atomic uint64_t tw[MAX_SLOTS][RING];	/* write time of (slot, seq) */
static _Atomic uint32_t tseq[MAX_SLOTS][RING];
static _Atomic uint64_t *slot_word[MAX_SLOTS];	/* slot id -> region word */
static const volatile uint64_t *watch[MAX_SLOTS];	/* what the monitor reads */
static int nwatch;
static volatile int stop, measuring;
static unsigned long hist[HIST_US + 1], writes, seen, late_writes;
static int churn_cpu = -1, mon_cpu = -1;
static double rate = 100;

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void pin(int cpu)
{
	cpu_set_t s;

	if (cpu < 0)
		return;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	if (sched_setaffinity(0, sizeof(s), &s))
		perror("sched_setaffinity");
}

static void *churn(void *arg)
{
	uint64_t interval = (uint64_t)(1e9 / (rate * nslots)), next, next_hb;
	uint32_t seq[MAX_SLOTS];
	int g = 0;

	(void)arg;
	pin(churn_cpu);
	for (int i = 0; i < nslots; i++)
		seq[i] = i;
	next = next_hb = now_ns();
	while (!stop) {
		uint64_t now = now_ns();

		if (now >= next_hb) {
			for (int i = 0; i < nreg; i++)
				atomic_fetch_add(&regs[i].r->heartbeat, 1);
			next_hb += 500000;
		}
		if (now < next) {
			__builtin_ia32_pause();
			continue;
		}
		seq[g] += MAX_SLOTS;
		{
			uint32_t s = seq[g], k = (s / MAX_SLOTS) % RING, cls = 1 + (s / MAX_SLOTS) % 3;

			atomic_store_explicit(&tw[g][k], now, memory_order_relaxed);
			atomic_store_explicit(&tseq[g][k], s, memory_order_release);
			atomic_store(slot_word[g], VS_WORD3(s, cls, cls));
		}
		if (measuring) {
			writes++;
			if (now - next > 100000)	/* >100 us behind schedule */
				late_writes++;
		}
		g = (g + 1) % nslots;
		next += interval;
		if (now > next + 10000000)	/* fell >10 ms behind: don't burst */
			next = now;
	}
	return NULL;
}

static void *monitor(void *arg)
{
	static uint64_t last[MAX_SLOTS];

	(void)arg;
	pin(mon_cpu);
	while (!stop) {
		for (int i = 0; i < nwatch; i++) {
			uint64_t w = *watch[i], t;
			uint32_t s, g, k;

			if (w == last[i])
				continue;
			last[i] = w;
			s = VS_WORD_SEQ(w);
			if (s < MAX_SLOTS || !measuring)
				continue;
			g = s % MAX_SLOTS;
			k = (s / MAX_SLOTS) % RING;
			if ((int)g >= nslots || atomic_load_explicit(&tseq[g][k], memory_order_acquire) != s)
				continue;
			t = now_ns() - atomic_load_explicit(&tw[g][k], memory_order_relaxed);
			hist[t / 1000 > HIST_US ? HIST_US : t / 1000]++;
			seen++;
		}
	}
	return NULL;
}

/*
 * host_agent's .bss: the newest map named "nvsched_.bss" (libbpf keeps the
 * first 8 characters of the object name) at least as large as the skeleton's
 * struct (the map is larger: the skeleton leaves out static variables).
 * verbose: list the .bss maps seen, to diagnose a failed lookup.
 */
static const struct nvsched_host__bss *find_bss(int verbose)
{
	__u32 id = 0, best = 0, best_size = 0;
	long pg = sysconf(_SC_PAGESIZE);
	void *p;
	int fd;

	while (!bpf_map_get_next_id(id, &id)) {
		struct bpf_map_info info = {};
		__u32 len = sizeof(info);

		fd = bpf_map_get_fd_by_id(id);
		if (fd < 0)
			continue;
		if (!bpf_obj_get_info_by_fd(fd, &info, &len) && strstr(info.name, ".bss")) {
			if (verbose)
				fprintf(stderr, "  map id %u name '%s' value_size %u flags 0x%x\n",
					id, info.name, info.value_size, info.map_flags);
			if (!strncmp(info.name, "nvsched_", 8) &&
			    info.value_size >= sizeof(struct nvsched_host__bss)) {
				best = id;
				best_size = info.value_size;
			}
		}
		close(fd);
	}
	if (!best || (fd = bpf_map_get_fd_by_id(best)) < 0)
		return NULL;
	p = mmap(NULL, (best_size + pg - 1) / pg * pg, PROT_READ, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED && verbose)
		perror("mmap .bss");
	close(fd);
	return p == MAP_FAILED ? NULL : p;
}

static uint64_t agent_ns(int pid)
{
	char path[64];
	unsigned long long ns = 0;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/schedstat", pid);
	if ((f = fopen(path, "r"))) {
		if (fscanf(f, "%llu", &ns) != 1)
			ns = 0;
		fclose(f);
	}
	return ns;
}

static long pct(double p)
{
	unsigned long want = (unsigned long)(p * seen), acc = 0;

	for (long i = 0; i <= HIST_US; i++) {
		acc += hist[i];
		if (acc > want)
			return i;
	}
	return HIST_US;
}

static long maxlag(void)
{
	for (long i = HIST_US; i >= 0; i--)
		if (hist[i])
			return i;
	return 0;
}

int main(int argc, char **argv)
{
	int opt, agent = 0, dry = 0;
	double secs = 10;
	pthread_t tc, tm;
	uint64_t a0, a1, t0, t1;

	while ((opt = getopt(argc, argv, "r:t:a:c:m:D")) != -1) {
		switch (opt) {
		case 'r': rate = atof(optarg); break;
		case 't': secs = atof(optarg); break;
		case 'a': agent = atoi(optarg); break;
		case 'c': churn_cpu = atoi(optarg); break;
		case 'm': mon_cpu = atoi(optarg); break;
		case 'D': dry = 1; break;
		default: goto usage;
		}
	}
	if (optind >= argc || rate <= 0 || secs <= 0 || (!dry && agent <= 0))
		goto usage;

	for (int a = optind; a < argc; a++) {
		char path[512], *colon;
		struct reg *rg;

		if (nreg >= MAX_REGIONS)
			goto usage;
		snprintf(path, sizeof(path), "%s", argv[a]);
		colon = strrchr(path, ':');
		if (!colon)
			goto usage;
		*colon = '\0';
		rg = &regs[nreg];
		rg->nv = atoi(colon + 1);
		rg->base = nslots;
		if (rg->nv < 1 || rg->nv > NVSCHED_MAX_VCPUS || nslots + rg->nv > MAX_SLOTS)
			goto usage;
		if (!(rg->r = map_region(path, NULL)))
			return 1;
		rg->r->magic = 0;
		atomic_thread_fence(memory_order_seq_cst);
		rg->r->version = NVSCHED_VERSION;
		rg->r->nr_vcpus = rg->nv;
		rg->r->default_class = VS_NORMAL;
		atomic_store(&rg->r->heartbeat, 1);
		for (int n = 0; n < rg->nv; n++) {
			slot_word[nslots + n] = &rg->r->slot[n].word;
			atomic_store(&rg->r->slot[n].word, VS_WORD3(nslots + n, 0, VS_IDLE));
		}
		atomic_thread_fence(memory_order_release);
		rg->r->magic = NVSCHED_MAGIC;
		nslots += rg->nv;
		nreg++;
	}

	if (pthread_create(&tc, NULL, churn, NULL))
		return 1;

	if (dry) {
		for (int i = 0; i < nslots; i++)
			watch[i] = (const volatile uint64_t *)slot_word[i];
		nwatch = nslots;
	} else {
		const struct nvsched_host__bss *bss = NULL;

		for (int i = 0; i < 50 && !(bss = find_bss(0)); i++)
			usleep(100000);
		if (!bss) {
			fprintf(stderr, "slotchurn: no nvsched_host .bss map found (host_agent running? root?); .bss maps:\n");
			find_bss(1);
			stop = 1;
			pthread_join(tc, NULL);
			return 1;
		}
		for (int i = 0; i < nslots && i < 256; i++)
			watch[i] = &bss->vcpu_word[i];
		nwatch = nslots < 256 ? nslots : 256;
	}
	if (pthread_create(&tm, NULL, monitor, NULL))
		return 1;

	usleep(1500000);		/* host_agent: header ok -> LIVE, first copies */
	a0 = agent ? agent_ns(agent) : 0;
	t0 = now_ns();
	measuring = 1;
	usleep((useconds_t)(secs * 1e6));
	measuring = 0;
	t1 = now_ns();
	a1 = agent ? agent_ns(agent) : 0;
	usleep(20000);
	stop = 1;
	pthread_join(tc, NULL);
	pthread_join(tm, NULL);

	printf("SCALE regions=%d slots=%d rate=%.0f writes=%lu seen=%lu late_writes=%lu "
	       "lag_p50=%ld lag_p99=%ld lag_p999=%ld lag_max=%ld agent_cpu=%.1f\n",
	       nreg, nslots, rate, writes, seen, late_writes,
	       pct(.5), pct(.99), pct(.999), maxlag(),
	       agent ? (a1 - a0) * 100.0 / (t1 - t0) : 0.0);
	return 0;

usage:
	fprintf(stderr, "usage: slotchurn -r RATE -t SECS -a AGENT_PID [-c CPU] [-m CPU] [-D] REGION:NVCPUS ...\n");
	return 2;
}
