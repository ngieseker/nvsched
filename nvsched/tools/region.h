/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Map a nvsched region. Shared by slotdump/slotpoke (and later the agents).
 *
 * path may be:
 *   - a file, e.g. /dev/shm/nvsched-vm0 on the host
 *   - a PCI BAR, e.g. /sys/bus/pci/devices/0000:00:04.0/resource2 in the guest
 *   - "auto": in a guest, find the ivshmem device (1af4:1110) and map its BAR2;
 *             on the host, use /dev/shm/nvsched-vm0
 */
#ifndef __NVSCHED_REGION_H
#define __NVSCHED_REGION_H

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "nvsched_shm.h"

static int read_hex_file(const char *path, unsigned *val)
{
	FILE *f = fopen(path, "r");
	int ok;

	if (!f)
		return -1;
	ok = fscanf(f, "%x", val) == 1;
	fclose(f);
	return ok ? 0 : -1;
}

/* Find the first ivshmem PCI device. Writes its resource2 path into buf. */
static int find_ivshmem_bar(char *buf, size_t len)
{
	DIR *d = opendir("/sys/bus/pci/devices");
	struct dirent *e;
	char p[512];
	unsigned vendor, device;
	int found = -1;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/vendor", e->d_name);
		if (read_hex_file(p, &vendor) || vendor != 0x1af4)
			continue;
		snprintf(p, sizeof(p), "/sys/bus/pci/devices/%s/device", e->d_name);
		if (read_hex_file(p, &device) || device != 0x1110)
			continue;
		snprintf(buf, len, "/sys/bus/pci/devices/%s/resource2", e->d_name);
		found = 0;
		break;
	}
	closedir(d);
	return found;
}

static struct nvsched_region *map_region(const char *path, const char **resolved)
{
	static char buf[512];
	struct nvsched_region *r;
	struct stat st;
	int fd;

	if (!path || !strcmp(path, "auto")) {
		if (find_ivshmem_bar(buf, sizeof(buf)) == 0)
			path = buf;
		else
			path = "/dev/shm/nvsched-vm0";
	}
	if (resolved)
		*resolved = path;

	fd = open(path, O_RDWR);
	if (fd < 0) {
		perror(path);
		return NULL;
	}
	if (fstat(fd, &st) == 0 && st.st_size && st.st_size < (off_t)sizeof(*r)) {
		fprintf(stderr, "%s: too small (%lld < %zu)\n", path,
			(long long)st.st_size, sizeof(*r));
		close(fd);
		return NULL;
	}
	r = mmap(NULL, sizeof(*r), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (r == MAP_FAILED) {
		perror("mmap");
		return NULL;
	}
	return r;
}

#endif /* __NVSCHED_REGION_H */
