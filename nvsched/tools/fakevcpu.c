// SPDX-License-Identifier: GPL-2.0
/*
 * fakevcpu - stand-in for a QEMU process when testing host_agent without a VM.
 *
 *   fakevcpu [-n THREADS] [-d DUTY%]
 *
 * Spawns THREADS threads named "CPU <n>/KVM" (as QEMU does with
 * debug-threads=on). Each burns CPU for DUTY% of every 10 ms period and sleeps
 * for the rest, so it is enqueued and dispatched often. Prints its pid.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static int duty = 50;

static long long now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void *vcpu(void *arg)
{
	const long long period = 10000000LL;		/* 10 ms */
	long long busy = period * duty / 100;
	struct timespec idle = { 0, period - busy };
	volatile unsigned long x = 0;

	(void)arg;
	for (;;) {
		long long end = now_ns() + busy;

		while (now_ns() < end)
			x++;
		if (idle.tv_nsec)
			nanosleep(&idle, NULL);
	}
	return NULL;
}

int main(int argc, char **argv)
{
	int n = 2, opt;

	while ((opt = getopt(argc, argv, "n:d:")) != -1) {
		if (opt == 'n')
			n = atoi(optarg);
		else if (opt == 'd')
			duty = atoi(optarg);
		else {
			fprintf(stderr, "usage: fakevcpu [-n THREADS] [-d DUTY%%]\n");
			return 2;
		}
	}
	if (duty < 1 || duty > 100 || n < 1 || n > 64) {
		fprintf(stderr, "bad arguments\n");
		return 2;
	}
	for (int i = 0; i < n; i++) {
		pthread_t t;
		char name[16];

		pthread_create(&t, NULL, vcpu, NULL);
		snprintf(name, sizeof(name), "CPU %d/KVM", i);
		pthread_setname_np(t, name);
	}
	printf("%d\n", getpid());
	fflush(stdout);
	pause();
	return 0;
}
