/* Finds the histogram bucket of a duration. Include after vmlinux.h. */
#ifndef LATENCY_BPF_H
#define LATENCY_BPF_H

#include <bpf/bpf_helpers.h>
#include "observer.h"

static __always_inline __u32 highest_bit(__u64 value)
{
	__u32 bit = 0;

	if (value >> 32) {
		value >>= 32;
		bit += 32;
	}
	if (value >> 16) {
		value >>= 16;
		bit += 16;
	}
	if (value >> 8) {
		value >>= 8;
		bit += 8;
	}
	if (value >> 4) {
		value >>= 4;
		bit += 4;
	}
	if (value >> 2) {
		value >>= 2;
		bit += 2;
	}
	if (value >> 1)
		bit += 1;
	return bit;
}

/* The highest bit picks the power of two, the next two bits its quarter. */
static __always_inline __u32 latency_bucket(__u64 duration_ns)
{
	__u32 shift, bucket;

	if (duration_ns < LATENCY_PARTS)
		return duration_ns;

	shift = highest_bit(duration_ns) - 2;
	bucket = shift * LATENCY_PARTS + (duration_ns >> shift);
	if (bucket >= LATENCY_BUCKETS)
		return LATENCY_BUCKETS - 1;
	return bucket;
}

#endif /* LATENCY_BPF_H */
