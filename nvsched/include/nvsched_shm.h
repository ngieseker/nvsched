/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nvsched_shm.h - layout of the per-VM ivshmem region shared between the
 * guest agent and the host agent, plus the class enum used everywhere.
 *
 * The enum and constants are safe to include from BPF programs; the region
 * structs (which use C11 atomics) are userspace-only.
 */
#ifndef __NVSCHED_SHM_H
#define __NVSCHED_SHM_H

#define NVSCHED_MAGIC		0x56534348u	/* "VSCH" */
#define NVSCHED_VERSION		2	/* 2: last-active class in bits 8-15 */
#define NVSCHED_MAX_VCPUS	64
#define NVSCHED_REGION_SIZE	(1u << 20)	/* ivshmem BAR size (power of two) */

enum nvsched_class {
	VS_IDLE		= 0,	/* only ever published, never assigned */
	VS_LOW		= 1,
	VS_NORMAL	= 2,
	VS_HIGH		= 3,
	VS_NR_CLASSES,
};

/*
 * word = (seq << 32) | (last << 8) | class
 *   class  what the CPU is running now (VS_IDLE if idle)
 *   last   the highest class it ran within the last wake window (guest_agent
 *          --wake-window-ms, default 20 ms), carried forward while idle, so the
 *          host knows the class to wake an idle vCPU with even if the agent
 *          never copied the short non-idle burst itself
 */
#define VS_WORD3(seq, last, cls)	(((unsigned long long)(seq) << 32) |		\
					 (((unsigned int)(last) & 0xff) << 8) |		\
					 ((unsigned int)(cls) & 0xff))
#define VS_WORD(seq, cls)	VS_WORD3(seq, 0, cls)
#define VS_WORD_SEQ(w)		((unsigned int)((w) >> 32))
#define VS_WORD_CLASS(w)	((unsigned int)(w) & 0xff)
#define VS_WORD_LAST(w)		(((unsigned int)(w) >> 8) & 0xff)

#ifndef __bpf__
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <strings.h>

struct nvsched_slot {				/* one cache line per vCPU */
	_Atomic uint64_t word;			/* (seq << 32) | class */
	uint64_t reserved[7];			/* steal time etc. (stretch goal) */
} __attribute__((aligned(64)));

struct nvsched_region {
	uint32_t magic, version;
	uint32_t nr_vcpus;
	uint32_t default_class;			/* used by host if the guest goes silent */
	_Atomic uint64_t heartbeat;		/* guest agent increments every loop */
	uint8_t  pad[40];
	struct nvsched_slot slot[NVSCHED_MAX_VCPUS];	/* index = guest CPU number */
};

_Static_assert(sizeof(struct nvsched_slot) == 64, "slot must be one cache line");
_Static_assert(__builtin_offsetof(struct nvsched_region, slot) == 64, "header must be one cache line");
_Static_assert(sizeof(struct nvsched_region) <= NVSCHED_REGION_SIZE, "region too large");

static const char *const nvsched_class_names[VS_NR_CLASSES] = {
	"IDLE", "LOW", "NORMAL", "HIGH",
};

static inline const char *nvsched_class_name(uint32_t c)
{
	return c < VS_NR_CLASSES ? nvsched_class_names[c] : "?";
}

/* Accepts "idle"/"low"/"normal"/"high" (any case) or a number. -1 on error. */
static inline int nvsched_parse_class(const char *s)
{
	for (int i = 0; i < VS_NR_CLASSES; i++)
		if (!strcasecmp(s, nvsched_class_names[i]))
			return i;
	if (s[0] >= '0' && s[0] <= '9' && s[1] == '\0' && s[0] - '0' < VS_NR_CLASSES)
		return s[0] - '0';
	return -1;
}
#endif /* !__bpf__ */

#endif /* __NVSCHED_SHM_H */
