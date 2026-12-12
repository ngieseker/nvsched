// SPDX-License-Identifier: GPL-2.0
/*
 * guest_agent - run nvsched_guest and publish each guest CPU's class to the host.
 *
 *   guest_agent [options] [--high PID|COMM]... [--low PID|COMM]...
 *
 *   --high X / --low X   class for a process, by pid or by exact comm
 *                        (re-resolved every --rescan-ms so new processes are picked up)
 *   -d PATH              region (default: auto = the ivshmem BAR)
 *   --default CLASS      default_class written into the region header (normal)
 *   --poll-us N          copy-loop period (default 500; 0 = busy-poll). Keep it
 *                        above KVM's halt_poll_ns (200 us): at 50 us the vCPU never
 *                        halts and burns a whole host CPU
 *   --rescan-ms N        /proc rescan period (default 1000)
 *   --max-wait-ms N      longest a lower class may wait before it is served (10)
 *   --wake-window-ms N   a CPU wakes with the highest class it ran in the last N ms (20)
 *   --waits              print every long wait as it happens and wait histograms on exit
 *   --tick-refresh       policy_v2 sticky: re-publish every tick so 'last' expires
 *   --long-wait-us N     what counts as a long wait (3000)
 *   -v                   print stats every second
 *
 * Loop: for each CPU, if cpu_word[i] (written by the BPF scheduler) changed since
 * the last copy, store it into region->slot[i].word; then bump the heartbeat.
 * The agent runs HIGH inside the guest, but its own class is never published.
 * On exit every slot is set to IDLE and the heartbeat stops.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <scx/common.h>
#include "nvsched_shm.h"
#include "region.h"
#include "nvsched_guest.bpf.skel.h"
#include "waitstats.h"

#define MAX_RULES	64
#define MAX_TGIDS	4096	/* must match nvsched_guest.bpf.c */

struct rule {
	char comm[16];		/* empty for pid rules */
	pid_t pid;
	int cls;
};

struct entry {
	pid_t tgid;
	int cls;
};

static struct rule rules[MAX_RULES];
static int nr_rules;
static struct entry cur[MAX_TGIDS], next[MAX_TGIDS];
static int nr_cur, nr_next;
static volatile sig_atomic_t exit_req;

static void sigint_handler(int sig)
{
	exit_req = 1;
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s [-v] [-d PATH] [--default CLASS] [--poll-us N] [--rescan-ms N]\n"
		"          [--high PID|COMM]... [--low PID|COMM]...\n", prog);
	exit(2);
}

static void add_rule(const char *arg, int cls)
{
	struct rule *r;
	char *end;
	long pid;

	if (nr_rules >= MAX_RULES) {
		fprintf(stderr, "too many rules\n");
		exit(2);
	}
	r = &rules[nr_rules++];
	r->cls = cls;
	pid = strtol(arg, &end, 10);
	if (*arg && !*end && pid > 0)
		r->pid = pid;
	else
		snprintf(r->comm, sizeof(r->comm), "%s", arg);
}

static void next_add(pid_t tgid, int cls)
{
	for (int i = 0; i < nr_next; i++) {
		if (next[i].tgid == tgid) {
			if (cls > next[i].cls)	/* overlapping rules: higher class wins */
				next[i].cls = cls;
			return;
		}
	}
	if (nr_next < MAX_TGIDS)
		next[nr_next++] = (struct entry){ tgid, cls };
}

static int find(struct entry *set, int n, pid_t tgid)
{
	for (int i = 0; i < n; i++)
		if (set[i].tgid == tgid)
			return i;
	return -1;
}

/* Resolve rules against /proc and sync the tgid_class map. */
static void rescan(int map_fd, bool verbose)
{
	char path[300], comm[32];
	struct dirent *e;
	DIR *d;

	nr_next = 0;
	next_add(getpid(), VS_HIGH);		/* the agent itself */

	for (int i = 0; i < nr_rules; i++) {
		if (rules[i].pid && !kill(rules[i].pid, 0))
			next_add(rules[i].pid, rules[i].cls);
	}
	d = opendir("/proc");
	while (d && (e = readdir(d))) {
		FILE *f;

		if (!isdigit(e->d_name[0]))
			continue;
		snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
		if (!(f = fopen(path, "r")))
			continue;
		if (!fgets(comm, sizeof(comm), f))
			comm[0] = '\0';
		fclose(f);
		comm[strcspn(comm, "\n")] = '\0';
		for (int i = 0; i < nr_rules; i++)
			if (rules[i].comm[0] && !strcmp(rules[i].comm, comm))
				next_add(atoi(e->d_name), rules[i].cls);
	}
	if (d)
		closedir(d);

	/* Add/update new entries, delete vanished ones. */
	for (int i = 0; i < nr_next; i++) {
		int j = find(cur, nr_cur, next[i].tgid);
		__u32 k = next[i].tgid, v = next[i].cls;

		if (j >= 0 && cur[j].cls == next[i].cls)
			continue;
		if (bpf_map_update_elem(map_fd, &k, &v, BPF_ANY) == 0 && verbose)
			printf("tgid %u -> %s\n", k, nvsched_class_name(v));
	}
	for (int j = 0; j < nr_cur; j++) {
		__u32 k = cur[j].tgid;

		if (find(next, nr_next, cur[j].tgid) < 0) {
			bpf_map_delete_elem(map_fd, &k);
			if (verbose)
				printf("tgid %u gone\n", k);
		}
	}
	memcpy(cur, next, sizeof(next[0]) * nr_next);
	nr_cur = nr_next;
	fflush(stdout);
}

/* One long wait of a guest task in nvsched_guest. */
static int handle_wait_event(void *ctx, void *data, size_t len)
{
	const struct nvsched_wait_event *e = data;
	char path[64], comm[32] = "?";
	FILE *f;

	if (len < sizeof(*e))
		return 0;
	snprintf(path, sizeof(path), "/proc/%u/comm", e->pid);
	if ((f = fopen(path, "r"))) {
		if (fgets(comm, sizeof(comm), f))
			comm[strcspn(comm, "\n")] = '\0';
		fclose(f);
	}
	wait_event_stamp(stdout, e);		/* when the wait ended, not when printed */
	printf("LONGWAIT %s (pid %u) %s waited %.2f ms, ran on CPU %d;\n    ",
	       comm, e->pid, nvsched_class_name(e->cls), e->wait_ns / 1e6, e->cpu);
	wait_event_tail(stdout, e);
	fflush(stdout);
	return 0;
}

int main(int argc, char **argv)
{
	static const struct option longopts[] = {
		{ "high", required_argument, NULL, 'H' },
		{ "low", required_argument, NULL, 'L' },
		{ "default", required_argument, NULL, 'D' },
		{ "poll-us", required_argument, NULL, 'p' },
		{ "rescan-ms", required_argument, NULL, 'r' },
		{ "verbose", no_argument, NULL, 'v' },
		{ "max-wait-ms", required_argument, NULL, 'W' },
		{ "waits", no_argument, NULL, 'w' },
		{ "tick-refresh", no_argument, NULL, 'X' },
		{ "wake-window-ms", required_argument, NULL, 'K' },
		{ "long-wait-us", required_argument, NULL, 'T' },
		{ "help", no_argument, NULL, 'h' },
		{}
	};
	const char *path = "auto", *resolved;
	struct nvsched_guest *skel;
	struct nvsched_region *r;
	struct bpf_link *link;
	uint64_t last[NVSCHED_MAX_VCPUS], next_rescan, next_stats, nr_copies = 0;
	long poll_us = 500, rescan_ms = 1000;
	double max_wait_ms = 10;
	long long_wait_us = 3000;
	double wake_window_ms = 20;
	bool show_waits = false;
	bool opt_tick_refresh = false;
	struct ring_buffer *rb = NULL;
	int def_cls = VS_NORMAL, nr_cpus, opt, map_fd;
	bool verbose = false;
	__u64 ecode;

	while ((opt = getopt_long(argc, argv, "d:vh", longopts, NULL)) != -1) {
		switch (opt) {
		case 'H': add_rule(optarg, VS_HIGH); break;
		case 'L': add_rule(optarg, VS_LOW); break;
		case 'D':
			def_cls = nvsched_parse_class(optarg);
			if (def_cls <= VS_IDLE)
				usage(argv[0]);
			break;
		case 'p': poll_us = strtol(optarg, NULL, 0); break;
		case 'r': rescan_ms = strtol(optarg, NULL, 0); break;
		case 'd': path = optarg; break;
		case 'v': verbose = true; break;
		case 'W': max_wait_ms = strtod(optarg, NULL); break;
		case 'w': show_waits = true; break;
		case 'X': opt_tick_refresh = true; break;
		case 'K': wake_window_ms = strtod(optarg, NULL); break;
		case 'T': long_wait_us = strtol(optarg, NULL, 0); break;
		default: usage(argv[0]);
		}
	}
	if (poll_us < 0 || rescan_ms < 1)
		usage(argv[0]);

	nr_cpus = libbpf_num_possible_cpus();
	if (nr_cpus > NVSCHED_MAX_VCPUS) {
		fprintf(stderr, "%d CPUs, only the first %d are published\n", nr_cpus, NVSCHED_MAX_VCPUS);
		nr_cpus = NVSCHED_MAX_VCPUS;
	}

	r = map_region(path, &resolved);
	if (!r)
		return 1;

	libbpf_set_strict_mode(LIBBPF_STRICT_ALL);
	signal(SIGINT, sigint_handler);
	signal(SIGTERM, sigint_handler);

	/* 1. Load and attach the scheduler. */
	skel = SCX_OPS_OPEN(nvsched_guest_ops, nvsched_guest);
	skel->rodata->agent_tgid = getpid();
	skel->rodata->max_wait_ns = max_wait_ms * 1e6;
	skel->rodata->long_wait_ns = long_wait_us * 1000ULL;
	skel->rodata->tick_refresh = opt_tick_refresh;
	skel->rodata->wake_window_ns = wake_window_ms * 1e6;
	SCX_OPS_LOAD(skel, nvsched_guest_ops, nvsched_guest, uei);
	map_fd = bpf_map__fd(skel->maps.tgid_class);
	rescan(map_fd, verbose);			/* classes in place before attach */
	link = SCX_OPS_ATTACH(skel, nvsched_guest_ops, nvsched_guest);

	/* 2. Region header: invalidate, fill, then mark valid. */
	r->magic = 0;
	atomic_thread_fence(memory_order_seq_cst);
	r->version = NVSCHED_VERSION;
	r->nr_vcpus = nr_cpus;
	r->default_class = def_cls;
	atomic_store(&r->heartbeat, 0);
	for (int i = 0; i < NVSCHED_MAX_VCPUS; i++) {
		last[i] = skel->bss->cpu_word[i];
		atomic_store(&r->slot[i].word, last[i]);
	}
	atomic_thread_fence(memory_order_release);
	r->magic = NVSCHED_MAGIC;
	printf("nvsched_guest attached; region %s, %d CPUs, default %s, poll %ld us\n",
	       resolved, nr_cpus, nvsched_class_name(def_cls), poll_us);
	fflush(stdout);

	if (show_waits) {
		rb = ring_buffer__new(bpf_map__fd(skel->maps.wait_events), handle_wait_event, NULL, NULL);
		if (!rb)
			fprintf(stderr, "wait events: ring_buffer__new failed\n");
	}

	/* 3. Copy loop. */
	next_rescan = now_ns() + rescan_ms * 1000000ULL;
	next_stats = now_ns() + 1000000000ULL;
	while (!exit_req && !UEI_EXITED(skel, uei)) {
		uint64_t now;

		for (int i = 0; i < nr_cpus; i++) {
			uint64_t w = skel->bss->cpu_word[i];

			if (w != last[i]) {
				atomic_store(&r->slot[i].word, w);
				last[i] = w;
				nr_copies++;
			}
		}
		atomic_fetch_add(&r->heartbeat, 1);
		if (rb)
			ring_buffer__consume(rb);

		now = now_ns();
		if (now >= next_rescan) {
			rescan(map_fd, verbose);
			next_rescan = now + rescan_ms * 1000000ULL;
		}
		if (verbose && now >= next_stats) {
			printf("hb=%llu publishes=%llu copies=%llu  slots:",
			       (unsigned long long)atomic_load(&r->heartbeat),
			       (unsigned long long)skel->bss->nr_publish,
			       (unsigned long long)nr_copies);
			for (int i = 0; i < nr_cpus; i++)
				printf(" %d=%s", i, nvsched_class_name(VS_WORD_CLASS(last[i])));
			printf("\n");
			fflush(stdout);
			next_stats = now + 1000000000ULL;
		}
		if (poll_us) {
			struct timespec ts = { poll_us / 1000000, (poll_us % 1000000) * 1000 };

			nanosleep(&ts, NULL);
		}
	}

	/* 4. Leave every slot IDLE (new seq) and stop the heartbeat. */
	for (int i = 0; i < nr_cpus; i++) {
		uint64_t w = atomic_load(&r->slot[i].word);

		atomic_store(&r->slot[i].word, VS_WORD(VS_WORD_SEQ(w) + 1, VS_IDLE));
	}
	if (rb) {
		ring_buffer__consume(rb);
		ring_buffer__free(rb);
	}
	if (show_waits) {
		char label[32];

		printf("== guest wait (queued -> running) by class:\n");
		for (int c = VS_LOW; c < VS_NR_CLASSES; c++) {
			snprintf(label, sizeof(label), "class %s", nvsched_class_name(c));
			wait_hist_line(stdout, label, (const unsigned long long *)skel->bss->wait_hist[c]);
		}
		printf("== long waits: %llu (dropped events %llu)\n",
		       (unsigned long long)skel->bss->nr_long_waits,
		       (unsigned long long)skel->bss->nr_long_wait_drops);
		fflush(stdout);
	}
	bpf_link__destroy(link);
	ecode = UEI_REPORT(skel, uei);
	nvsched_guest__destroy(skel);
	return UEI_ECODE_RESTART(ecode) ? 1 : 0;
}
