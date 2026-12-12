/* Types shared by memory.bpf.c and memory.c. */
#ifndef MEMORY_STATS_H
#define MEMORY_STATS_H

#include "observer.h"

enum fault_type {
	FAULT_MINOR, /* the page was already in memory, or only needed zeros */
	FAULT_MAJOR, /* the page had to be read from the disk */
	NUM_FAULT_TYPES,
};

/* How long each page fault took, for one CPU. */
struct fault_stats {
	struct syscall_latency durations[NUM_FAULT_TYPES];
};

/* Pages of the process that are in memory (resident set size). */
struct resident_pages {
	__s64 file;      /* program code, libraries, mapped files */
	__s64 anonymous; /* heap and stack */
	__s64 shared;    /* shared memory */
};

#endif /* MEMORY_STATS_H */
