// SPDX-License-Identifier: GPL-2.0
/*
 * burn - CPU-bound throughput task (the benchmark's batch workload).
 *   burn SECS [WARMUP]   loop for SECS; count only after the first WARMUP seconds;
 *                        print "RESULT ops=N rate=R" (Mops/s over the counted part)
 * Copy it to a different name to change its comm (the guest agent matches comm).
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int main(int argc, char **argv)
{
	double secs = argc > 1 ? atof(argv[1]) : 10, warm = argc > 2 ? atof(argv[2]) : 0, el;
	struct timespec t0, t;
	volatile unsigned long x = 0;
	unsigned long ops = 0;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		for (int i = 0; i < 100000; i++)
			x++;
		clock_gettime(CLOCK_MONOTONIC, &t);
		el = (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
		if (el >= warm)
			ops += 100000;
		if (el >= secs)
			break;
	}
	printf("RESULT ops=%lu rate=%.2f\n", ops, el > warm ? ops / (el - warm) / 1e6 : 0.0);
	return 0;
}
