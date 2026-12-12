// SPDX-License-Identifier: GPL-2.0
/*
 * slotdump - print a nvsched region's header and slots.
 *
 *   slotdump [-d PATH] [-a] [-w MS] [-r OFFSET]
 *     -a        show all NVSCHED_MAX_VCPUS slots, not just nr_vcpus
 *     -w MS     watch: check every MS milliseconds (at least 1) and reprint when a
 *               slot or the header changes; heartbeat ticks alone don't reprint
 *     -r OFF    also print the raw u64 at OFFSET (pairs with "slotpoke raw")
 *     -s SECS   sample every 1 ms for SECS seconds and print, per slot, the share of
 *               samples in each class and how many times seq changed
 *
 * PATH defaults to "auto" (ivshmem BAR in a guest, /dev/shm/nvsched-vm0 on the host).
 */
#include <time.h>
#include "region.h"

static void dump(struct nvsched_region *r, const char *path, int all, long raw_off)
{
	unsigned n = r->nr_vcpus;
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	printf("[%ld.%03ld] %s magic=0x%08x(%s) version=%u nr_vcpus=%u default=%s heartbeat=%llu\n",
	       (long)ts.tv_sec, ts.tv_nsec / 1000000, path, r->magic,
	       r->magic == NVSCHED_MAGIC ? "ok" : "BAD", r->version, n,
	       nvsched_class_name(r->default_class),
	       (unsigned long long)atomic_load(&r->heartbeat));
	if (raw_off >= 0)
		printf("  raw[0x%lx] = 0x%016llx\n", raw_off,
		       (unsigned long long)atomic_load((_Atomic uint64_t *)((char *)r + raw_off)));
	if (all || n > NVSCHED_MAX_VCPUS)
		n = NVSCHED_MAX_VCPUS;
	for (unsigned i = 0; i < n; i++) {
		uint64_t w = atomic_load(&r->slot[i].word);

		printf("  slot %2u  seq %-10u %s\n", i, VS_WORD_SEQ(w),
		       nvsched_class_name(VS_WORD_CLASS(w)));
	}
	fflush(stdout);
}

/*
 * Cheap change detector over the header and the slot words shown. The heartbeat
 * is left out: the guest agent bumps it every poll (500 us), so including it
 * would reprint on every check.
 */
static uint64_t fingerprint(struct nvsched_region *r, long raw_off, int all)
{
	unsigned n = all || r->nr_vcpus > NVSCHED_MAX_VCPUS ? NVSCHED_MAX_VCPUS : r->nr_vcpus;
	uint64_t h = r->magic ^ ((uint64_t)r->nr_vcpus << 32) ^ r->default_class;

	if (raw_off >= 0)
		h = h * 1099511628211ull ^ atomic_load((_Atomic uint64_t *)((char *)r + raw_off));
	for (unsigned i = 0; i < n; i++)
		h = h * 1099511628211ull ^ atomic_load(&r->slot[i].word);
	return h;
}

/* Sample the slots every 1 ms for secs seconds; print class occupancy per slot. */
static void sample(struct nvsched_region *r, const char *path, double secs, int all)
{
	unsigned n = all || r->nr_vcpus > NVSCHED_MAX_VCPUS ? NVSCHED_MAX_VCPUS : r->nr_vcpus;
	static unsigned long cnt[NVSCHED_MAX_VCPUS][VS_NR_CLASSES + 1], changes[NVSCHED_MAX_VCPUS];
	static unsigned long idle_last[NVSCHED_MAX_VCPUS][VS_NR_CLASSES + 1];
	uint32_t last_seq[NVSCHED_MAX_VCPUS];
	struct timespec ts = { 0, 1000000 }, t0, t;
	uint64_t hb0 = atomic_load(&r->heartbeat);
	unsigned long samples = 0;
	double el;

	for (unsigned i = 0; i < n; i++)
		last_seq[i] = VS_WORD_SEQ(atomic_load(&r->slot[i].word));
	clock_gettime(CLOCK_MONOTONIC, &t0);
	do {
		for (unsigned i = 0; i < n; i++) {
			uint64_t w = atomic_load(&r->slot[i].word);
			uint32_t c = VS_WORD_CLASS(w);

			cnt[i][c < VS_NR_CLASSES ? c : VS_NR_CLASSES]++;
			if (c == VS_IDLE) {
				uint32_t l = VS_WORD_LAST(w);

				idle_last[i][l < VS_NR_CLASSES ? l : VS_NR_CLASSES]++;
			}
			if (VS_WORD_SEQ(w) != last_seq[i]) {
				changes[i] += VS_WORD_SEQ(w) - last_seq[i];
				last_seq[i] = VS_WORD_SEQ(w);
			}
		}
		samples++;
		nanosleep(&ts, NULL);
		clock_gettime(CLOCK_MONOTONIC, &t);
		el = (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
	} while (el < secs);

	printf("%s: %lu samples over %.2f s, heartbeat +%llu, magic %s\n", path, samples, el,
	       (unsigned long long)(atomic_load(&r->heartbeat) - hb0),
	       r->magic == NVSCHED_MAGIC ? "ok" : "BAD");
	printf("  slot   IDLE    LOW  NORMAL   HIGH   seq changes   while IDLE, last = none/LOW/NORMAL/HIGH\n");
	for (unsigned i = 0; i < n; i++) {
		printf("  %4u", i);
		for (int c = 0; c < VS_NR_CLASSES; c++)
			printf(" %5.1f%%", 100.0 * cnt[i][c] / samples);
		printf("   %-10lu", changes[i]);
		if (cnt[i][VS_IDLE])
			for (int c = 0; c < VS_NR_CLASSES; c++)
				printf(" %5.1f%%", 100.0 * idle_last[i][c] / cnt[i][VS_IDLE]);
		printf("\n");
	}
	fflush(stdout);
	memset(cnt, 0, sizeof(cnt));
	memset(changes, 0, sizeof(changes));
	memset(idle_last, 0, sizeof(idle_last));
}

int main(int argc, char **argv)
{
	const char *path = "auto", *resolved;
	struct nvsched_region *r;
	long watch_ms = -1, raw_off = -1;
	double sample_secs = 0;
	int all = 0, opt;

	while ((opt = getopt(argc, argv, "d:aw:r:s:h")) != -1) {
		switch (opt) {
		case 'd': path = optarg; break;
		case 'a': all = 1; break;
		case 'w': {
			char *end;

			watch_ms = strtol(optarg, &end, 0);
			if (*end || end == optarg || watch_ms < 1) {
				fprintf(stderr, "-w needs a period in ms (>= 1), got '%s'\n", optarg);
				return 2;
			}
			break;
		}
		case 'r': raw_off = strtol(optarg, NULL, 0); break;
		case 's': sample_secs = strtod(optarg, NULL); break;
		default:
			fprintf(stderr, "usage: slotdump [-d PATH] [-a] [-w MS] [-r OFFSET] [-s SECS]\n");
			return 2;
		}
	}
	if (raw_off >= 0 && (raw_off % 8 || raw_off + 8 > (long)sizeof(*r))) {
		fprintf(stderr, "OFFSET must be 8-aligned and < %zu\n", sizeof(*r));
		return 2;
	}

	r = map_region(path, &resolved);
	if (!r)
		return 1;

	if (sample_secs > 0) {
		sample(r, resolved, sample_secs, all);
		return 0;
	}
	dump(r, resolved, all, raw_off);
	if (watch_ms < 0)
		return 0;

	uint64_t last = fingerprint(r, raw_off, all);
	struct timespec ts = { watch_ms / 1000, (watch_ms % 1000) * 1000000 };

	for (;;) {
		nanosleep(&ts, NULL);
		uint64_t now = fingerprint(r, raw_off, all);

		if (now != last) {
			dump(r, resolved, all, raw_off);
			last = now;
		}
	}
}
