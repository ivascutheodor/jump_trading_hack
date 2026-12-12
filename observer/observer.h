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
	/* Alerts lost because the ring buffer was full. */
	__u64 dropped_alerts;
};

/* Where a thread was when it entered a system call. */
struct syscall_entry {
	__u64 start_ns;
	/* Scheduler counters of the thread, read only when alerts are on. */
	__u64 run_delay_ns; /* total time spent waiting for a CPU */
	__u64 sleeps;       /* times it went to sleep by itself */
};

#define ALERT_STACK_DEPTH 16

/* One system call slower than the threshold, sent through the ring buffer. */
struct alert {
	__u64 time_ns; /* when it returned, CLOCK_MONOTONIC */
	__u64 duration_ns;
	__u64 runnable_ns; /* part of the call spent waiting for a CPU */
	__u64 sleeps;      /* times the thread went to sleep during the call */
	__s64 ret;
	__u32 tid; /* as seen from the observer's PID namespace */
	__u32 syscall;
	__u64 stack_depth; /* frames in stack */
	__u64 stack[ALERT_STACK_DEPTH]; /* user return addresses, innermost first */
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
