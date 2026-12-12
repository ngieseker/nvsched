// SPDX-License-Identifier: GPL-2.0
/*
 * spin - CPU-bound test process with a recognizable comm ("spin").
 *   spin [SECONDS]      busy-loop for SECONDS (default: forever)
 */
#include <stdlib.h>
#include <time.h>

int main(int argc, char **argv)
{
	double secs = argc > 1 ? atof(argv[1]) : 0;
	struct timespec t0, t;
	volatile unsigned long x = 0;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		for (int i = 0; i < 1000000; i++)
			x++;
		if (secs > 0) {
			clock_gettime(CLOCK_MONOTONIC, &t);
			if ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9 >= secs)
				return 0;
		}
	}
}
