// SPDX-License-Identifier: GPL-2.0
/*
 * slotpoke - write into a nvsched region (testing tool).
 *
 *   slotpoke [-d PATH] init NR_VCPUS [DEFAULT_CLASS]   write the header
 *   slotpoke [-d PATH] set SLOT CLASS                  publish CLASS in SLOT (bumps seq)
 *   slotpoke [-d PATH] beat [N]                        bump heartbeat N times (default 1)
 *   slotpoke [-d PATH] heartbeat [SECONDS [PERIOD_US]] bump heartbeat every PERIOD_US
 *                                                      (default 1000) for SECONDS (0/omitted
 *                                                      = until killed); stands in for the
 *                                                      guest agent's loop
 *   slotpoke [-d PATH] raw OFFSET VALUE                store a raw u64 at OFFSET (M0 check)
 *
 * PATH defaults to "auto" (ivshmem BAR in a guest, /dev/shm/nvsched-vm0 on the host).
 */
#include <errno.h>
#include <time.h>
#include "region.h"

static void usage(void)
{
	fprintf(stderr,
		"usage: slotpoke [-d PATH] init NR_VCPUS [DEFAULT_CLASS]\n"
		"       slotpoke [-d PATH] set SLOT CLASS\n"
		"       slotpoke [-d PATH] beat [N]\n"
		"       slotpoke [-d PATH] heartbeat [SECONDS [PERIOD_US]]\n"
		"       slotpoke [-d PATH] raw OFFSET VALUE\n"
		"CLASS: idle|low|normal|high or 0-3\n");
	exit(2);
}

static unsigned long long num(const char *s)
{
	char *end;
	unsigned long long v;

	errno = 0;
	v = strtoull(s, &end, 0);
	if (errno || *end) {
		fprintf(stderr, "bad number: %s\n", s);
		exit(2);
	}
	return v;
}

int main(int argc, char **argv)
{
	const char *path = "auto", *resolved;
	struct nvsched_region *r;
	int opt;

	while ((opt = getopt(argc, argv, "d:h")) != -1) {
		if (opt == 'd')
			path = optarg;
		else
			usage();
	}
	argc -= optind;
	argv += optind;
	if (argc < 1)
		usage();

	r = map_region(path, &resolved);
	if (!r)
		return 1;

	if (!strcmp(argv[0], "init")) {
		unsigned nr, def = VS_NORMAL;

		if (argc < 2)
			usage();
		nr = num(argv[1]);
		if (nr == 0 || nr > NVSCHED_MAX_VCPUS) {
			fprintf(stderr, "NR_VCPUS must be 1..%d\n", NVSCHED_MAX_VCPUS);
			return 2;
		}
		if (argc > 2 && (int)(def = nvsched_parse_class(argv[2])) < 0)
			usage();
		r->magic = 0;			/* invalidate first: host resyncs */
		atomic_thread_fence(memory_order_seq_cst);
		r->version = NVSCHED_VERSION;
		r->nr_vcpus = nr;
		r->default_class = def;
		atomic_store(&r->heartbeat, 0);
		for (unsigned i = 0; i < NVSCHED_MAX_VCPUS; i++)
			atomic_store(&r->slot[i].word, VS_WORD(0, VS_IDLE));
		atomic_thread_fence(memory_order_release);
		r->magic = NVSCHED_MAGIC;	/* last: marks the header valid */
		printf("%s: initialized nr_vcpus=%u default=%s\n", resolved, nr,
		       nvsched_class_name(def));
	} else if (!strcmp(argv[0], "set")) {
		unsigned slot;
		int cls;
		uint64_t old, new;

		if (argc < 3)
			usage();
		slot = num(argv[1]);
		cls = nvsched_parse_class(argv[2]);
		if (slot >= NVSCHED_MAX_VCPUS || cls < 0)
			usage();
		old = atomic_load(&r->slot[slot].word);
		new = VS_WORD3(VS_WORD_SEQ(old) + 1, cls != VS_IDLE ? cls : (int)VS_WORD_LAST(old), cls);
		atomic_store(&r->slot[slot].word, new);
		printf("%s: slot %u: seq %u %s -> seq %u %s\n", resolved, slot,
		       VS_WORD_SEQ(old), nvsched_class_name(VS_WORD_CLASS(old)),
		       VS_WORD_SEQ(new), nvsched_class_name(cls));
	} else if (!strcmp(argv[0], "beat")) {
		unsigned long long n = argc > 1 ? num(argv[1]) : 1;

		for (unsigned long long i = 0; i < n; i++)
			atomic_fetch_add(&r->heartbeat, 1);
		printf("%s: heartbeat %llu\n", resolved,
		       (unsigned long long)atomic_load(&r->heartbeat));
	} else if (!strcmp(argv[0], "heartbeat")) {
		double secs = argc > 1 ? strtod(argv[1], NULL) : 0;
		long period_us = argc > 2 ? (long)num(argv[2]) : 1000;
		struct timespec ts = { period_us / 1000000, (period_us % 1000000) * 1000 }, t0, t;

		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (;;) {
			atomic_fetch_add(&r->heartbeat, 1);
			nanosleep(&ts, NULL);
			if (secs > 0) {
				clock_gettime(CLOCK_MONOTONIC, &t);
				if ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9 >= secs)
					break;
			}
		}
		printf("%s: heartbeat %llu\n", resolved,
		       (unsigned long long)atomic_load(&r->heartbeat));
	} else if (!strcmp(argv[0], "raw")) {
		unsigned long long off, val;

		if (argc < 3)
			usage();
		off = num(argv[1]);
		val = num(argv[2]);
		if (off % 8 || off + 8 > sizeof(*r)) {
			fprintf(stderr, "OFFSET must be 8-aligned and < %zu\n", sizeof(*r));
			return 2;
		}
		atomic_store((_Atomic uint64_t *)((char *)r + off), val);
		printf("%s: [0x%llx] = 0x%llx\n", resolved, off, val);
	} else {
		usage();
	}
	return 0;
}
