#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <linux/types.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "latency.h"
#include "scheduler.h"
#include "scheduler.skel.h"
#include "scheduler_stats.h"

#define NSEC_PER_SEC 1000000000ULL
#define NSEC_PER_USEC 1000ULL

/* Everything measured since the observer started. */
struct totals {
	struct scheduler_stats stats;
	struct syscall_latency run_delay;
};

struct scheduler_reader {
	struct scheduler_bpf *skel;
	int num_cpus;

	/* Buffers for one read of each map. */
	struct scheduler_stats *per_cpu_stats;
	struct syscall_latency *per_cpu_delay;
	struct thread_times *threads;
	__u64 *thread_keys;

	struct totals previous;
	struct totals interval; /* changes since the last sample */
	__u64 sampled_at_ns;
	__u64 interval_ns;
};

/* Same clock as bpf_ktime_get_ns(). */
static __u64 now_ns(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * NSEC_PER_SEC + now.tv_nsec;
}

int scheduler_start(struct scheduler_reader **result, pid_t pid,
		    const struct stat *pid_namespace, int num_cpus)
{
	struct scheduler_reader *reader;
	int err = -ENOMEM;

	reader = calloc(1, sizeof(*reader));
	if (!reader)
		return -ENOMEM;

	reader->num_cpus = num_cpus;
	reader->per_cpu_stats = calloc(num_cpus, sizeof(*reader->per_cpu_stats));
	reader->per_cpu_delay = calloc(num_cpus, sizeof(*reader->per_cpu_delay));
	reader->threads = calloc(MAX_THREADS, sizeof(*reader->threads));
	reader->thread_keys = calloc(MAX_THREADS, sizeof(*reader->thread_keys));
	if (!reader->per_cpu_stats || !reader->per_cpu_delay ||
	    !reader->threads || !reader->thread_keys)
		goto fail;

	reader->skel = scheduler_bpf__open();
	if (!reader->skel) {
		err = -errno;
		goto fail;
	}
	reader->skel->rodata->target_tgid = pid;
	reader->skel->rodata->namespace_ino = pid_namespace->st_ino;

	err = scheduler_bpf__load(reader->skel);
	if (!err)
		err = scheduler_bpf__attach(reader->skel);
	if (err)
		goto fail;

	reader->sampled_at_ns = now_ns();
	*result = reader;
	return 0;

fail:
	scheduler_stop(reader);
	return err;
}

void scheduler_stop(struct scheduler_reader *reader)
{
	if (!reader)
		return;
	scheduler_bpf__destroy(reader->skel);
	free(reader->per_cpu_stats);
	free(reader->per_cpu_delay);
	free(reader->threads);
	free(reader->thread_keys);
	free(reader);
}

/* Counters and times of finished threads, added up over all CPUs. */
static int read_stats(struct scheduler_reader *reader,
		      struct scheduler_stats *total)
{
	__u32 key = 0;
	int cpu, state, err;

	err = bpf_map__lookup_elem(
		reader->skel->maps.stats, &key, sizeof(key),
		reader->per_cpu_stats,
		reader->num_cpus * sizeof(*reader->per_cpu_stats), 0);
	if (err)
		return err;

	for (cpu = 0; cpu < reader->num_cpus; cpu++) {
		const struct scheduler_stats *stats =
			&reader->per_cpu_stats[cpu];

		for (state = 0; state < NUM_THREAD_STATES; state++)
			total->time_ns[state] += stats->time_ns[state];
		total->voluntary_switches += stats->voluntary_switches;
		total->involuntary_switches += stats->involuntary_switches;
		total->migrations += stats->migrations;
		total->lost_threads += stats->lost_threads;
	}
	return 0;
}

/*
 * Add the times of live threads. The kernel only updates them when the state
 * changes, so add the time since then too. Otherwise a thread that computes
 * for 10 seconds would show 0% CPU until it stops.
 */
static int add_live_threads(struct scheduler_reader *reader,
			    struct scheduler_stats *total, __u64 now)
{
	int map_fd = bpf_map__fd(reader->skel->maps.threads);
	__u32 count = MAX_THREADS;
	__u32 position, i;
	int state, err;

	err = bpf_map_lookup_batch(map_fd, NULL, &position, reader->thread_keys,
				   reader->threads, &count, NULL);
	if (err && err != -ENOENT) /* ENOENT: reached the end of the map */
		return err;

	for (i = 0; i < count; i++) {
		const struct thread_times *thread = &reader->threads[i];

		for (state = 0; state < NUM_THREAD_STATES; state++)
			total->time_ns[state] += thread->time_ns[state];
		if (thread->state < NUM_THREAD_STATES && now > thread->since)
			total->time_ns[thread->state] += now - thread->since;
	}
	return 0;
}

static int read_run_delay(struct scheduler_reader *reader,
			  struct syscall_latency *total)
{
	__u32 key = 0, bucket;
	int cpu, err;

	err = bpf_map__lookup_elem(
		reader->skel->maps.run_delay, &key, sizeof(key),
		reader->per_cpu_delay,
		reader->num_cpus * sizeof(*reader->per_cpu_delay), 0);
	if (err)
		return err;

	for (cpu = 0; cpu < reader->num_cpus; cpu++)
		for (bucket = 0; bucket < LATENCY_BUCKETS; bucket++)
			total->buckets[bucket] +=
				reader->per_cpu_delay[cpu].buckets[bucket];
	return 0;
}

/*
 * Change of one counter. The maps are read while the kernel updates them, so a
 * time can look slightly smaller than before; the next sample makes up for it.
 */
static __u64 advance(__u64 *previous, __u64 current)
{
	__u64 change;

	if (current <= *previous)
		return 0;
	change = current - *previous;
	*previous = current;
	return change;
}

int scheduler_sample(struct scheduler_reader *reader)
{
	struct scheduler_stats *previous = &reader->previous.stats;
	struct scheduler_stats *interval = &reader->interval.stats;
	struct totals current = {0};
	__u64 now = now_ns();
	int state, err;
	__u32 bucket;

	err = read_stats(reader, &current.stats);
	if (!err)
		err = add_live_threads(reader, &current.stats, now);
	if (!err)
		err = read_run_delay(reader, &current.run_delay);
	if (err)
		return err;

	for (state = 0; state < NUM_THREAD_STATES; state++)
		interval->time_ns[state] = advance(
			&previous->time_ns[state], current.stats.time_ns[state]);
	interval->voluntary_switches = advance(
		&previous->voluntary_switches, current.stats.voluntary_switches);
	interval->involuntary_switches =
		advance(&previous->involuntary_switches,
			current.stats.involuntary_switches);
	interval->migrations =
		advance(&previous->migrations, current.stats.migrations);
	interval->lost_threads =
		advance(&previous->lost_threads, current.stats.lost_threads);
	for (bucket = 0; bucket < LATENCY_BUCKETS; bucket++)
		reader->interval.run_delay.buckets[bucket] =
			advance(&reader->previous.run_delay.buckets[bucket],
				current.run_delay.buckets[bucket]);

	reader->interval_ns = now - reader->sampled_at_ns;
	reader->sampled_at_ns = now;
	return 0;
}

static void print_counter(const char *name, __u64 value)
{
	printf("\"%s\":%llu,", name, (unsigned long long)value);
}

void scheduler_print(const struct scheduler_reader *reader)
{
	const struct scheduler_stats *stats = &reader->interval.stats;
	const __u64 *time_ns = stats->time_ns;

	printf("{");
	/* 100 is one full CPU; several threads can use more. */
	printf("\"cpu_percent\":%.1f,",
	       100.0 * time_ns[THREAD_RUNNING] / reader->interval_ns);
	print_counter("running_us", time_ns[THREAD_RUNNING] / NSEC_PER_USEC);
	print_counter("blocked_us", time_ns[THREAD_BLOCKED] / NSEC_PER_USEC);
	print_counter("runnable_us", time_ns[THREAD_RUNNABLE] / NSEC_PER_USEC);
	print_counter("voluntary_switches", stats->voluntary_switches);
	print_counter("involuntary_switches", stats->involuntary_switches);
	print_counter("migrations", stats->migrations);
	print_counter("lost_threads", stats->lost_threads);
	printf("\"run_delay\":{");
	latency_print_percentiles(&reader->interval.run_delay);
	printf("}}");
}
