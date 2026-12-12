/* Types shared by blkio.bpf.c and blkio.c. */
#ifndef BLKIO_STATS_H
#define BLKIO_STATS_H

#include "observer.h"

/* What a request asks the disk to do */
enum blkio_operation {
	BLKIO_READ,
	BLKIO_WRITE,
	BLKIO_FLUSH, /* write the disk's cache to stable storage */
	BLKIO_OTHER, /* discard, zeroing, ... */
	NUM_BLKIO_OPERATIONS,
};

struct blkio_stats {
	/* How long the requests took, as a histogram like the syscalls */
	struct syscall_latency latency[NUM_BLKIO_OPERATIONS];
	__u64 bytes[NUM_BLKIO_OPERATIONS];
};

#endif /* BLKIO_STATS_H */
