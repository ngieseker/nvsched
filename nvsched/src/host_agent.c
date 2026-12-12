// SPDX-License-Identifier: GPL-2.0
/*
 * host_agent - load nvsched_host, attach QEMU vCPU threads to it, and feed it
 * the per-vCPU class each guest publishes in its ivshmem region.
 *
 *   host_agent [options] --vm NAME:QEMU_PID[:CLASS[:SHM_PATH]] [--vm ...]
 *
 *   CLASS     the VM's default class (low|normal|high). Used whenever the guest
 *             is silent. If omitted: the region's default_class, else normal.
 *   SHM_PATH  the VM's region; default /dev/shm/nvsched-NAME.
 *
 * Per VM, the agent is in one of three states:
 *   NOHDR   region missing or header invalid -> default class on all vCPUs
 *   SILENT  header ok, heartbeat not moving for --stale-ms -> default class
 *   LIVE    heartbeat moving -> slot words copied into vcpu_word[] when seq advances
 *
 * vCPU threads are found by name ("CPU <n>/KVM", needs -name ...,debug-threads=on);
 * n is the guest CPU number and the slot index.
 *
 * Clean exit (SIGINT/SIGTERM) puts the threads back to SCHED_OTHER. If the agent
 * is killed outright, the kernel unloads the scheduler when its link fd closes
 * and the threads fall back to the fair class on their own.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <scx/common.h>
#include "nvsched_shm.h"
#include "nvsched_host.bpf.skel.h"
#include "waitstats.h"

#ifndef SCHED_EXT
#define SCHED_EXT 7
#endif

#define MAX_HOST_VCPUS	256	/* must match nvsched_host.bpf.c */
#define MAX_VMS		16

enum vm_state { VM_NOHDR, VM_SILENT, VM_LIVE };
static const char *const state_names[] = { "NOHDR", "SILENT", "LIVE" };

struct vm {
	char name[64];
	char shm_path[256];
	pid_t qemu_pid;
	int cli_cls;			/* -1 if not given */
	int def_cls;			/* effective default class */
	struct nvsched_region *r;	/* NULL if no region (static mode) */
	enum vm_state state;
	uint64_t last_hb;
	uint64_t hb_change_ns;
	/* counters */
	uint64_t nr_copies, nr_backwards, nr_fallbacks;
};

struct vcpu {
	pid_t tid;
	int vm;
	int guest_cpu;
	int switched;
	uint32_t last_seq;
	uint32_t bad_seq;		/* last backwards seq counted, to count it once */
	uint32_t cls;			/* class last written to vcpu_word */
	int force;			/* copy the slot next time regardless of seq */
};

static struct vm vms[MAX_VMS];
static int nr_vms;
static struct vcpu vcpus[MAX_HOST_VCPUS];
static int nr_vcpus;
static volatile sig_atomic_t exit_req;
static struct nvsched_host *skel;
static bool verbose;
static bool static_mode;
static bool show_waits;
static uint64_t stale_ns = 100 * 1000000ULL;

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

/* Events are stamped with CLOCK_MONOTONIC so they line up with trace_clock=mono. */
#define event(fmt, ...) do {							\
	uint64_t __t = now_ns();						\
	printf("[%llu.%06llu] " fmt "\n", (unsigned long long)(__t / 1000000000ULL),	\
	       (unsigned long long)(__t % 1000000000ULL / 1000), ##__VA_ARGS__);	\
	fflush(stdout);								\
} while (0)

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s [options] --vm NAME:QEMU_PID[:CLASS[:SHM_PATH]] [--vm ...]\n"
		"  CLASS        default class: low|normal|high (else region default, else normal)\n"
		"  SHM_PATH     region file (default /dev/shm/nvsched-NAME)\n"
		"  -v           log every class change and state change\n"
		"  -q           disable bpf_printk tracing\n"
		"  --static     M1 mode: ignore regions, use CLASS only\n"
		"  --poll-us N  copy-loop period (default 50; 0 = busy-poll)\n"
		"  --stale-ms N heartbeat timeout before falling back (default 100)\n"
		"  --cpu N      pin the agent to host CPU N\n"
		"  -s N         starvation-guard limit (default 16)\n"
		"  --max-wait-ms N  longest a lower class may wait before it is served (10)\n"
		"  --waits      print every long wait as it happens and wait histograms on exit\n"
		"  --long-wait-us N  what counts as a long wait (3000)\n"
		"  --sticky     policy_v2: vCPU class = max(current, guest's recent class)\n", prog);
	exit(2);
}

static void parse_vm(const char *arg)
{
	char buf[512], *p = buf, *name, *pid, *cls, *shm;
	struct vm *vm;

	if (nr_vms >= MAX_VMS) {
		fprintf(stderr, "too many VMs\n");
		exit(2);
	}
	snprintf(buf, sizeof(buf), "%s", arg);
	/* strsep, not strtok: an empty CLASS ("NAME:PID::PATH") must stay empty. */
	name = strsep(&p, ":");
	pid = strsep(&p, ":");
	cls = strsep(&p, ":");
	shm = p;			/* rest, may contain ':' */
	if (!name || !*name || !pid) {
		fprintf(stderr, "bad --vm '%s', want NAME:QEMU_PID[:CLASS[:SHM_PATH]]\n", arg);
		exit(2);
	}
	vm = &vms[nr_vms++];
	snprintf(vm->name, sizeof(vm->name), "%s", name);
	vm->qemu_pid = atoi(pid);
	vm->cli_cls = (cls && *cls) ? nvsched_parse_class(cls) : -1;
	if (shm && *shm)
		snprintf(vm->shm_path, sizeof(vm->shm_path), "%s", shm);
	else
		snprintf(vm->shm_path, sizeof(vm->shm_path), "/dev/shm/nvsched-%s", name);
	if (vm->qemu_pid <= 0 || (cls && *cls && vm->cli_cls <= VS_IDLE)) {
		fprintf(stderr, "bad --vm '%s' (class must be low|normal|high)\n", arg);
		exit(2);
	}
	vm->def_cls = vm->cli_cls > 0 ? vm->cli_cls : VS_NORMAL;
}

static struct nvsched_region *map_region(const char *path)
{
	struct nvsched_region *r;
	int fd = open(path, O_RDWR);

	if (fd < 0)
		return NULL;
	r = mmap(NULL, sizeof(*r), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	return r == MAP_FAILED ? NULL : r;
}

/* Find "CPU <n>/KVM" threads of one QEMU process. Returns how many were added. */
static int discover_vcpus(int vm_idx)
{
	struct vm *vm = &vms[vm_idx];
	char path[320], comm[64];
	struct dirent *e;
	DIR *d;
	int found = 0;

	snprintf(path, sizeof(path), "/proc/%d/task", vm->qemu_pid);
	d = opendir(path);
	if (!d) {
		fprintf(stderr, "%s: %s: %s\n", vm->name, path, strerror(errno));
		return -1;
	}
	while ((e = readdir(d))) {
		FILE *f;
		int n;

		if (!isdigit(e->d_name[0]))
			continue;
		snprintf(path, sizeof(path), "/proc/%d/task/%s/comm", vm->qemu_pid, e->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		if (!fgets(comm, sizeof(comm), f))
			comm[0] = '\0';
		fclose(f);
		if (sscanf(comm, "CPU %d/KVM", &n) != 1)
			continue;
		if (nr_vcpus >= MAX_HOST_VCPUS) {
			fprintf(stderr, "too many vCPUs\n");
			break;
		}
		vcpus[nr_vcpus++] = (struct vcpu){
			.tid = atoi(e->d_name), .vm = vm_idx, .guest_cpu = n,
		};
		found++;
	}
	closedir(d);
	if (!found)
		fprintf(stderr, "%s: no 'CPU n/KVM' threads under pid %d "
			"(was QEMU started with -name ...,debug-threads=on?)\n",
			vm->name, vm->qemu_pid);
	return found;
}

static int set_policy(pid_t tid, int policy)
{
	struct sched_param sp = { .sched_priority = 0 };

	return sched_setscheduler(tid, policy, &sp);
}

static void restore_all(void)
{
	for (int i = 0; i < nr_vcpus; i++) {
		if (!vcpus[i].switched)
			continue;
		if (set_policy(vcpus[i].tid, SCHED_OTHER) && errno != ESRCH)
			fprintf(stderr, "tid %d: restore SCHED_OTHER: %s\n",
				vcpus[i].tid, strerror(errno));
		vcpus[i].switched = 0;
	}
}

/* Write a word for vCPU idx and log a class change. */
static void put_word(int idx, uint64_t w, const char *why)
{
	struct vcpu *vc = &vcpus[idx];
	uint32_t cls = VS_WORD_CLASS(w);

	skel->bss->vcpu_word[idx] = w;
	if (verbose && cls != vc->cls)
		event("%s cpu%d tid %d: %s -> %s (%s, seq %u)", vms[vc->vm].name,
		      vc->guest_cpu, vc->tid, nvsched_class_name(vc->cls),
		      nvsched_class_name(cls), why, VS_WORD_SEQ(w));
	vc->cls = cls;
}

/* Put every vCPU of a VM on its default class; resync seq on the next copy. */
static void apply_defaults(int vm_idx, const char *why)
{
	struct vm *vm = &vms[vm_idx];

	for (int i = 0; i < nr_vcpus; i++) {
		if (vcpus[i].vm != vm_idx)
			continue;
		skel->bss->vcpu_default[i] = vm->def_cls;
		put_word(i, VS_WORD(0, vm->def_cls), why);
		vcpus[i].force = 1;
	}
}

static void set_state(int vm_idx, enum vm_state st, const char *detail)
{
	struct vm *vm = &vms[vm_idx];

	if (vm->state == st)
		return;
	if (verbose)
		event("%s: %s -> %s%s%s", vm->name, state_names[vm->state],
		      state_names[st], detail ? " " : "", detail ? detail : "");
	vm->state = st;
	if (st != VM_LIVE) {
		vm->nr_fallbacks++;
		apply_defaults(vm_idx, st == VM_NOHDR ? "no header" : "heartbeat stale");
	}
}

/* One pass over one VM's region. */
static void poll_vm(int vm_idx, uint64_t now)
{
	struct vm *vm = &vms[vm_idx];
	struct nvsched_region *r = vm->r;
	uint64_t hb;
	uint32_t nr;

	if (!r)
		return;

	if (r->magic != NVSCHED_MAGIC || r->version != NVSCHED_VERSION) {
		set_state(vm_idx, VM_NOHDR, NULL);
		return;
	}
	if (vm->state == VM_NOHDR) {
		/* Header (re)appeared: adopt its default, wait for a heartbeat. */
		if (vm->cli_cls < 0 && r->default_class > VS_IDLE && r->default_class < VS_NR_CLASSES)
			vm->def_cls = r->default_class;
		vm->last_hb = atomic_load(&r->heartbeat);
		vm->hb_change_ns = now;
		set_state(vm_idx, VM_SILENT, "(header ok, waiting for heartbeat)");
		return;
	}

	hb = atomic_load(&r->heartbeat);
	if (hb != vm->last_hb) {
		if (hb < vm->last_hb) {
			/* Guest re-initialized the region: seqs restart too. */
			for (int i = 0; i < nr_vcpus; i++)
				if (vcpus[i].vm == vm_idx)
					vcpus[i].last_seq = 0, vcpus[i].force = 1;
		}
		vm->last_hb = hb;
		vm->hb_change_ns = now;
		set_state(vm_idx, VM_LIVE, NULL);
	} else if (vm->state == VM_LIVE && now - vm->hb_change_ns > stale_ns) {
		char d[64];

		snprintf(d, sizeof(d), "(no heartbeat for %.1f ms)",
			 (now - vm->hb_change_ns) / 1e6);
		set_state(vm_idx, VM_SILENT, d);
	}
	if (vm->state != VM_LIVE)
		return;

	nr = r->nr_vcpus < NVSCHED_MAX_VCPUS ? r->nr_vcpus : NVSCHED_MAX_VCPUS;
	for (int i = 0; i < nr_vcpus; i++) {
		struct vcpu *vc = &vcpus[i];
		uint64_t w;
		uint32_t seq;

		if (vc->vm != vm_idx || vc->guest_cpu < 0 || (uint32_t)vc->guest_cpu >= nr)
			continue;
		w = atomic_load(&r->slot[vc->guest_cpu].word);
		seq = VS_WORD_SEQ(w);
		if (!vc->force) {
			if (seq == vc->last_seq)
				continue;
			if ((int32_t)(seq - vc->last_seq) < 0) {
				if (seq != vc->bad_seq) {
					vm->nr_backwards++;
					vc->bad_seq = seq;
				}
				continue;
			}
		}
		vc->force = 0;
		vc->last_seq = seq;
		vm->nr_copies++;
		put_word(i, w, "guest");
	}
}

static void print_stats(void)
{
	struct nvsched_host__bss *b = skel->bss;

#define U(x) ((unsigned long long)(x))
	printf("enq L/N/H=%llu/%llu/%llu  disp L/N/H=%llu/%llu/%llu  direct=%llu  starve=%llu"
	       "  kick preempt/idle/wakeup=%llu/%llu/%llu  tick_yield=%llu  keep_prev=%llu  wait_guard=%llu\n",
	       U(b->nr_enqueued[VS_LOW]), U(b->nr_enqueued[VS_NORMAL]), U(b->nr_enqueued[VS_HIGH]),
	       U(b->nr_dispatched[VS_LOW]), U(b->nr_dispatched[VS_NORMAL]), U(b->nr_dispatched[VS_HIGH]),
	       U(b->nr_direct), U(b->nr_starve_dispatch),
	       U(b->nr_kick_preempt), U(b->nr_kick_idle), U(b->nr_kick_wakeup), U(b->nr_tick_yield), U(b->nr_keep_prev), U(b->nr_wait_dispatch));
	for (int v = 0; v < nr_vms; v++) {
		struct vm *vm = &vms[v];

		if (!vm->r)
			continue;
		printf("  %s %-6s hb=%llu copies=%llu backwards=%llu fallbacks=%llu  classes:",
		       vm->name, state_names[vm->state], U(vm->last_hb), U(vm->nr_copies),
		       U(vm->nr_backwards), U(vm->nr_fallbacks));
		for (int i = 0; i < nr_vcpus; i++)
			if (vcpus[i].vm == v)
				printf(" cpu%d=%s", vcpus[i].guest_cpu, nvsched_class_name(vcpus[i].cls));
		printf("\n");
	}
#undef U
	fflush(stdout);
}

/* One long wait of a task in nvsched_host (normally a vCPU thread). */
static int handle_wait_event(void *ctx, void *data, size_t len)
{
	const struct nvsched_wait_event *e = data;

	if (len < sizeof(*e))
		return 0;
	wait_event_stamp(stdout, e);		/* when the wait ended, not when printed */
	if (e->idx < (unsigned)nr_vcpus) {
		struct vcpu *vc = &vcpus[e->idx];

		printf("LONGWAIT %s cpu%d tid %u %s waited %.2f ms, ran on host CPU %d;\n    ",
		       vms[vc->vm].name, vc->guest_cpu, e->pid, nvsched_class_name(e->cls),
		       e->wait_ns / 1e6, e->cpu);
	} else {
		printf("LONGWAIT tid %u %s waited %.2f ms, ran on host CPU %d;\n    ", e->pid,
		       nvsched_class_name(e->cls), e->wait_ns / 1e6, e->cpu);
	}
	wait_event_tail(stdout, e);
	fflush(stdout);
	return 0;
}

static void print_wait_summary(void)
{
	char label[64];

	printf("== host wait (queued -> running) by class:\n");
	for (int c = VS_LOW; c < VS_NR_CLASSES; c++) {
		snprintf(label, sizeof(label), "class %s", nvsched_class_name(c));
		wait_hist_line(stdout, label, (const unsigned long long *)skel->bss->wait_hist[c]);
	}
	printf("== host wait by vCPU:\n");
	for (int i = 0; i < nr_vcpus && i < 32; i++) {
		snprintf(label, sizeof(label), "%s cpu%d (tid %d)", vms[vcpus[i].vm].name,
			 vcpus[i].guest_cpu, vcpus[i].tid);
		wait_hist_line(stdout, label, (const unsigned long long *)skel->bss->vcpu_wait_hist[i]);
	}
	printf("== long waits: %llu (dropped events %llu)\n",
	       (unsigned long long)skel->bss->nr_long_waits,
	       (unsigned long long)skel->bss->nr_long_wait_drops);
	fflush(stdout);
}

int main(int argc, char **argv)
{
	static const struct option longopts[] = {
		{ "vm", required_argument, NULL, 'm' },
		{ "quiet", no_argument, NULL, 'q' },
		{ "verbose", no_argument, NULL, 'v' },
		{ "starve-limit", required_argument, NULL, 's' },
		{ "static", no_argument, NULL, 'S' },
		{ "poll-us", required_argument, NULL, 'p' },
		{ "stale-ms", required_argument, NULL, 't' },
		{ "cpu", required_argument, NULL, 'c' },
		{ "max-wait-ms", required_argument, NULL, 'W' },
		{ "waits", no_argument, NULL, 'w' },
		{ "sticky", no_argument, NULL, 'Y' },
		{ "long-wait-us", required_argument, NULL, 'L' },
		{ "help", no_argument, NULL, 'h' },
		{}
	};
	struct bpf_link *link;
	bool trace = true;
	long starve = 16, poll_us = 50, pin_cpu = -1;
	double max_wait_ms = 10;
	long long_wait_us = 3000;
	struct ring_buffer *rb = NULL;
	bool opt_sticky = false;
	int opt, map_fd;
	uint64_t next_stats;
	__u64 ecode;

	while ((opt = getopt_long(argc, argv, "m:qvs:h", longopts, NULL)) != -1) {
		switch (opt) {
		case 'm': parse_vm(optarg); break;
		case 'q': trace = false; break;
		case 'v': verbose = true; break;
		case 's': starve = strtol(optarg, NULL, 0); break;
		case 'S': static_mode = true; break;
		case 'p': poll_us = strtol(optarg, NULL, 0); break;
		case 't': stale_ns = strtoull(optarg, NULL, 0) * 1000000ULL; break;
		case 'c': pin_cpu = strtol(optarg, NULL, 0); break;
		case 'W': max_wait_ms = strtod(optarg, NULL); break;
		case 'w': show_waits = true; break;
		case 'Y': opt_sticky = true; break;
		case 'L': long_wait_us = strtol(optarg, NULL, 0); break;
		default: usage(argv[0]);
		}
	}
	if (!nr_vms || starve < 1 || poll_us < 0 || !stale_ns)
		usage(argv[0]);

	if (pin_cpu >= 0) {
		cpu_set_t set;

		CPU_ZERO(&set);
		CPU_SET(pin_cpu, &set);
		if (sched_setaffinity(0, sizeof(set), &set))
			fprintf(stderr, "pin to cpu %ld: %s\n", pin_cpu, strerror(errno));
	}

	libbpf_set_strict_mode(LIBBPF_STRICT_ALL);
	signal(SIGINT, sigint_handler);
	signal(SIGTERM, sigint_handler);

	/* 1. Load and attach the scheduler. */
	skel = SCX_OPS_OPEN(nvsched_host_ops, nvsched_host);
	skel->rodata->trace_enabled = trace;
	skel->rodata->starve_limit = starve;
	skel->rodata->max_wait_ns = max_wait_ms * 1e6;
	skel->rodata->long_wait_ns = long_wait_us * 1000ULL;
	skel->rodata->sticky_enabled = opt_sticky;
	if (opt_sticky)
		printf("policy_v2: sticky\n");
	SCX_OPS_LOAD(skel, nvsched_host_ops, nvsched_host, uei);
	link = SCX_OPS_ATTACH(skel, nvsched_host_ops, nvsched_host);
	map_fd = bpf_map__fd(skel->maps.tid_idx);

	/* 2. Map regions and find vCPU threads. */
	for (int v = 0; v < nr_vms; v++) {
		struct vm *vm = &vms[v];

		if (!static_mode) {
			vm->r = map_region(vm->shm_path);
			if (!vm->r)
				fprintf(stderr, "%s: %s: %s (static class only)\n", vm->name,
					vm->shm_path, strerror(errno));
		}
		discover_vcpus(v);
	}

	/* 3. Publish idx + default class, THEN switch policy (enable() reads tid_idx). */
	for (int i = 0; i < nr_vcpus; i++) {
		struct vcpu *vc = &vcpus[i];
		struct vm *vm = &vms[vc->vm];
		__u32 tid = vc->tid, idx = i;

		vc->cls = VS_IDLE;
		skel->bss->vcpu_default[idx] = vm->def_cls;
		put_word(i, VS_WORD(0, vm->def_cls), "start");
		vc->force = 1;
		if (bpf_map_update_elem(map_fd, &tid, &idx, BPF_ANY)) {
			fprintf(stderr, "tid %d: tid_idx update: %s\n", tid, strerror(errno));
			continue;
		}
		if (set_policy(vc->tid, SCHED_EXT)) {
			fprintf(stderr, "tid %d: sched_setscheduler(SCHED_EXT): %s\n",
				vc->tid, strerror(errno));
			continue;
		}
		vc->switched = 1;
		printf("%s: guest cpu %d  tid %d  idx %d  default %s  region %s\n", vm->name,
		       vc->guest_cpu, vc->tid, idx, nvsched_class_name(vm->def_cls),
		       vm->r ? vm->shm_path : "(none)");
	}
	fflush(stdout);

	if (show_waits) {
		rb = ring_buffer__new(bpf_map__fd(skel->maps.wait_events), handle_wait_event, NULL, NULL);
		if (!rb)
			fprintf(stderr, "wait events: ring_buffer__new failed\n");
	}

	/* 4. Copy loop. */
	next_stats = now_ns() + 1000000000ULL;
	while (!exit_req && !UEI_EXITED(skel, uei)) {
		uint64_t now = now_ns();

		for (int v = 0; v < nr_vms; v++)
			poll_vm(v, now);
		if (rb)
			ring_buffer__consume(rb);

		if (now >= next_stats) {
			print_stats();
			next_stats = now + 1000000000ULL;
		}
		if (poll_us) {
			struct timespec ts = { poll_us / 1000000, (poll_us % 1000000) * 1000 };

			nanosleep(&ts, NULL);
		}
	}

	if (rb) {
		ring_buffer__consume(rb);
		ring_buffer__free(rb);
	}
	if (show_waits)
		print_wait_summary();
	restore_all();
	bpf_link__destroy(link);
	ecode = UEI_REPORT(skel, uei);
	nvsched_host__destroy(skel);
	return UEI_ECODE_RESTART(ecode) ? 1 : 0;
}
