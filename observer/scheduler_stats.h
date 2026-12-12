/* Types shared by scheduler.bpf.c and scheduler.c. */
#ifndef SCHEDULER_STATS_H
#define SCHEDULER_STATS_H

#define MAX_THREADS 4096
#define UNKNOWN_CPU 0xffffffff

/* A thread is always in exactly one of these states. */
enum thread_state {
	THREAD_RUNNING,  /* on a CPU */
	THREAD_BLOCKED,  /* asleep: waiting for the disk, a message, a lock */
	THREAD_RUNNABLE, /* ready to run, waiting for a free CPU */
	NUM_THREAD_STATES,
};

struct thread_times {
	__u64 since; /* when the current state started */
	__u32 state; /* enum thread_state */
	__u32 last_cpu;
	__u64 time_ns[NUM_THREAD_STATES]; /* time in finished states */
};

struct scheduler_stats {
	/* Time of threads that have exited. */
	__u64 time_ns[NUM_THREAD_STATES];
	/* The thread went to sleep by itself. */
	__u64 voluntary_switches;
	/* The kernel took the CPU away while the thread could still run. */
	__u64 involuntary_switches;
	/* The thread continued on a different CPU than the last time. */
	__u64 migrations;
	/* Threads that did not fit in the map. */
	__u64 lost_threads;
};

#endif /* SCHEDULER_STATS_H */
