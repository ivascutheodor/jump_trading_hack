/* Types shared by the kernel programs and user space. */
#ifndef OBSERVER_H
#define OBSERVER_H

/* <10us, <100us, <1ms, <10ms, >=10ms */
#define SYSCALL_HIST_BUCKETS 5

struct syscall_stats {
	/* Completed syscalls, bucketed by duration. */
	__u64 duration_hist[SYSCALL_HIST_BUCKETS];
	/* Negative return values. */
	__u64 errors;
	/* Exits without a recorded entry. */
	__u64 unmatched_exits;
	/* Entry timestamps that could not be stored. */
	__u64 start_failures;
	/* Messages received whose age could not be measured. */
	__u64 skipped_messages;
};

/*
 * Latency histogram of one system call. Each power of two is split into
 * LATENCY_PARTS equal buckets, so a bucket is at most 25% wide.
 */
#define MAX_SYSCALLS 512
#define LATENCY_PARTS 4
/* Covers up to 2^36 ns (about 68 s); longer calls go in the last bucket. */
#define LATENCY_BUCKETS 140

struct syscall_latency {
	__u64 buckets[LATENCY_BUCKETS];
};

/*
 * The age of received market data messages is kept in the same map, under a
 * key that no system call uses (the last one on x86-64 is 471).
 */
#define MESSAGE_AGE_KEY (MAX_SYSCALLS - 1)

#endif /* OBSERVER_H */
