/* Latency alerts: slow system calls, sent by the kernel in a ring buffer. */
#ifndef ALERTS_H
#define ALERTS_H

#include <time.h>
#include <linux/types.h>
#include <bpf/libbpf.h>

#include "observer.h"

/* Most slow calls kept per interval for --top */
#define MAX_TOP 32

struct alerts {
	struct ring_buffer *buffer;
	/* Converts the kernel's CLOCK_MONOTONIC times to wall-clock time. */
	__s64 realtime_offset_ns;
	/* The slowest alerts of the current interval, slowest first */
	struct alert top[MAX_TOP];
	int top_size;  /* how many to keep; 0 keeps none */
	int top_count; /* how many are kept now */
};

int alerts_start(struct alerts *alerts, const struct bpf_map *map,
		 int top_size);
void alerts_stop(struct alerts *alerts);

/*
 * Print each alert as a JSON line as soon as it arrives, until `deadline`
 * (CLOCK_MONOTONIC) or until a signal comes.
 */
int alerts_poll_until(struct alerts *alerts, const struct timespec *deadline);

/* Print the alerts already in the buffer, without waiting. */
int alerts_flush(struct alerts *alerts);

/* Print the slowest alerts of the interval as a JSON array, then clear it. */
void alerts_print_top(struct alerts *alerts);

#endif /* ALERTS_H */
