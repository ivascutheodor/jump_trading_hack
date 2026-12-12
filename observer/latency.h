/* Latency percentiles per system call, computed from the kernel histograms. */
#ifndef LATENCY_H
#define LATENCY_H

#include <linux/types.h>
#include <bpf/libbpf.h>

#include "observer.h"

struct latency_reader {
	const struct bpf_map *map;
	int num_cpus;
	struct syscall_latency *per_cpu;  /* one entry per CPU */
	struct syscall_latency *previous; /* totals at the last sample */
	struct syscall_latency *interval; /* calls since the last sample */
};

int latency_init(struct latency_reader *reader, const struct bpf_map *map,
		 int num_cpus);
void latency_destroy(struct latency_reader *reader);

/* Read the map and compute the calls made since the previous sample. */
int latency_sample(struct latency_reader *reader);

/* Print the last sample as a JSON array, one object per system call used. */
void latency_print(const struct latency_reader *reader);

/* Print [bucket, calls] pairs over all system calls, without message ages. */
void latency_print_buckets(const struct latency_reader *reader);

/* Print one histogram as JSON fields: count, p50_us, p90_us, p99_us, max_us. */
void latency_print_percentiles(const struct syscall_latency *latency);

/* Name of a system call of this architecture, or NULL if it has none. */
const char *syscall_name(__u32 syscall);

#endif /* LATENCY_H */
