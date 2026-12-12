#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/types.h>
#include <bpf/libbpf.h>

#include "alerts.h"
#include "blkio.h"
#include "io.h"
#include "latency.h"
#include "memory.h"
#include "observer.h"
#include "observer.skel.h"
#include "scheduler.h"

#define SAMPLE_INTERVAL_SEC 1

/*
 * Where the producer of a socket workload puts its timestamp in each message,
 * from PacketData in <workload>/{unix,net}-sock/include/utils.h.
 */
struct message_layout {
	const char *name;
	__u32 size;
	__u32 timestamp_offset;
};

static const struct message_layout message_layouts[] = {
	/* timespec (16), price (4), symbol[7], padded to a multiple of 8 */
	{"unix", 32, 0},
	/* packed: symbol[7], price (4), then timespec (16) */
	{"net", 27, 11},
};

#define NUM_LAYOUTS (sizeof(message_layouts) / sizeof(message_layouts[0]))

static const struct option options[] = {
	{"alert-us", required_argument, NULL, 'a'},
	{"duration", required_argument, NULL, 'd'},
	{"io", no_argument, NULL, 'i'},
	{"blkio", no_argument, NULL, 'b'},
	{"top", required_argument, NULL, 't'},
	{0},
};

static volatile sig_atomic_t stopping;

static void on_signal(int sign)
{
	(void)sign;
	stopping = 1;
}

static int parse_number(const char *str, long min, long max, long *value)
{
	char *end;
	long val;

	errno = 0;
	val = strtol(str, &end, 10);
	if (errno || end == str || *end || val < min || val > max)
		return -1;

	*value = val;
	return 0;
}

static int usage(const char *program)
{
	fprintf(stderr,
		"Usage: %s [--alert-us N [--top N]] [--duration SECONDS] [--io] "
		"[--blkio] PID [unix|net]\n",
		program);
	return 1;
}

static const struct message_layout *find_layout(const char *name)
{
	size_t i;

	for (i = 0; i < NUM_LAYOUTS; i++) {
		if (!strcmp(message_layouts[i].name, name))
			return &message_layouts[i];
	}
	return NULL;
}

static void stats_add(struct syscall_stats *total,
			  const struct syscall_stats *cpu_stats)
{
	int bucket;

	for (bucket = 0; bucket < SYSCALL_HIST_BUCKETS; bucket++)
		total->duration_hist[bucket] += cpu_stats->duration_hist[bucket];

	total->errors += cpu_stats->errors;
	total->unmatched_exits += cpu_stats->unmatched_exits;
	total->start_failures += cpu_stats->start_failures;
	total->skipped_messages += cpu_stats->skipped_messages;
	total->dropped_alerts += cpu_stats->dropped_alerts;
}

static void stats_sub(struct syscall_stats *stats,
			  const struct syscall_stats *previous)
{
	int bucket;

	for (bucket = 0; bucket < SYSCALL_HIST_BUCKETS; bucket++)
		stats->duration_hist[bucket] -= previous->duration_hist[bucket];

	stats->errors -= previous->errors;
	stats->unmatched_exits -= previous->unmatched_exits;
	stats->start_failures -= previous->start_failures;
	stats->skipped_messages -= previous->skipped_messages;
	stats->dropped_alerts -= previous->dropped_alerts;
}

static int read_totals(const struct bpf_map *stats_map,
			   struct syscall_stats *per_cpu_stats, int num_cpus,
			   struct syscall_stats *total)
{
	__u32 key = 0;
	int cpu;
	int err;

	/* One lookup on a per-CPU map returns one entry for every CPU. */
	err = bpf_map__lookup_elem(stats_map, &key, sizeof(key), per_cpu_stats,
				   num_cpus * sizeof(*per_cpu_stats), 0);
	if (err)
		return err;

	memset(total, 0, sizeof(*total));
	for (cpu = 0; cpu < num_cpus; cpu++)
		stats_add(total, &per_cpu_stats[cpu]);

	return 0;
}

static void print_sample(pid_t pid, const struct syscall_stats *stats,
			 const struct latency_reader *latency,
			 const struct scheduler_reader *scheduler,
			 const struct memory_reader *memory,
			 const struct io_reader *io,
			 const struct blkio_reader *blkio,
			 struct alerts *alerts)
{
	unsigned long long calls = 0;
	int bucket;

	for (bucket = 0; bucket < SYSCALL_HIST_BUCKETS; bucket++)
		calls += stats->duration_hist[bucket];

	printf("{\"timestamp\":%lld,\"pid\":%d", (long long)time(NULL), pid);
	printf(",\"syscall_count\":%llu", calls);
	printf(",\"syscall_errors\":%llu", (unsigned long long)stats->errors);
	printf(",\"unmatched_exits\":%llu",
		   (unsigned long long)stats->unmatched_exits);
	printf(",\"start_failures\":%llu",
		   (unsigned long long)stats->start_failures);
	printf(",\"skipped_messages\":%llu",
		   (unsigned long long)stats->skipped_messages);
	printf(",\"dropped_alerts\":%llu",
	       (unsigned long long)stats->dropped_alerts);
	printf(",\"syscall_duration_histogram\":[");
	for (bucket = 0; bucket < SYSCALL_HIST_BUCKETS; bucket++)
		printf("%s%llu", bucket ? "," : "",
			   (unsigned long long)stats->duration_hist[bucket]);
	printf("],\"syscalls\":");
	latency_print(latency);
	printf(",\"duration_buckets\":");
	latency_print_buckets(latency);
	printf(",\"scheduler\":");
	scheduler_print(scheduler);
	if (memory) {
		printf(",\"memory\":");
		memory_print(memory);
	}
	if (io) {
		printf(",\"io\":");
		io_print(io);
	}
	if (blkio) {
		printf(",\"blkio\":");
		blkio_print(blkio);
	}
	if (alerts->top_size) {
		printf(",\"slowest\":");
		alerts_print_top(alerts);
	}
	printf("}\n");
	fflush(stdout);
}

int main(int argc, char **argv)
{
	struct syscall_stats previous = {0}, current, delta;
	const struct message_layout *layout = NULL;
	struct syscall_stats *per_cpu_stats = NULL;
	struct latency_reader latency = {0};
	struct scheduler_reader *scheduler = NULL;
	struct memory_reader *memory = NULL;
	struct io_reader *io = NULL;
	struct blkio_reader *blkio = NULL;
	struct observer_bpf *skel = NULL;
	struct alerts alerts = {0};
	struct timespec next_sample;
	struct stat pid_namespace;
	long pid, alert_us = 0, duration = 0, samples = 0, top = 0;
	bool target_gone = false, watch_io = false, watch_blkio = false;
	int args, opt;
	int ret = 1;
	int num_cpus;
	int err;

	/*
	 * --alert-us N: report each system call slower than N microseconds.
	 * --duration N: stop after N seconds.
	 * --io: report reads and writes for each file, socket or pipe.
	 * --top N: also list the N slowest alerts of each interval.
	 * --blkio: report how long the disks take to serve requests.
	 */
	while ((opt = getopt_long(argc, argv, "", options, NULL)) != -1) {
		if (opt == 'a' && !parse_number(optarg, 0, INT_MAX, &alert_us))
			continue;
		if (opt == 'd' && !parse_number(optarg, 1, INT_MAX, &duration))
			continue;
		if (opt == 'i') {
			watch_io = true;
			continue;
		}
		if (opt == 't' && !parse_number(optarg, 1, MAX_TOP, &top))
			continue;
		if (opt == 'b') {
			watch_blkio = true;
			continue;
		}
		return usage(argv[0]);
	}
	/* The list is built from the alerts, so it needs a threshold. */
	if (top && !alert_us)
		return usage(argv[0]);

	/* The optional layout turns on the message age, for socket workloads. */
	args = argc - optind;
	if (args < 1 || args > 2)
		return usage(argv[0]);
	if (parse_number(argv[optind], 1, INT_MAX, &pid))
		return usage(argv[0]);
	if (args == 2) {
		layout = find_layout(argv[optind + 1]);
		if (!layout)
			return usage(argv[0]);
	}

	/* Signal 0 only checks that the process exists. */
	if (kill(pid, 0) && errno == ESRCH) {
		fprintf(stderr, "No process with PID %ld\n", pid);
		return 1;
	}

	num_cpus = libbpf_num_possible_cpus();
	if (num_cpus <= 0) {
		fprintf(stderr, "Cannot determine CPU count: %s\n",
			strerror(-num_cpus));
		return 1;
	}

	/* The PID argument is relative to the observer's PID namespace. */
	if (stat("/proc/self/ns/pid", &pid_namespace)) {
		perror("Cannot read the PID namespace");
		return 1;
	}

	per_cpu_stats = calloc(num_cpus, sizeof(*per_cpu_stats));
	if (!per_cpu_stats) {
		perror("calloc");
		goto out;
	}

	skel = observer_bpf__open();
	if (!skel) {
		fprintf(stderr, "Failed to open BPF object\n");
		goto out;
	}
	skel->rodata->target_tgid = pid;
	skel->rodata->namespace_dev = pid_namespace.st_dev;
	skel->rodata->namespace_ino = pid_namespace.st_ino;
	if (layout) {
		skel->rodata->message_size = layout->size;
		skel->rodata->timestamp_offset = layout->timestamp_offset;
	}
	skel->rodata->alert_threshold_ns = alert_us * 1000ULL;

	err = observer_bpf__load(skel);
	if (!err)
		err = observer_bpf__attach(skel);
	if (err) {
		fprintf(stderr, "Failed to load/attach BPF programs: %s\n",
			strerror(-err));
		goto out;
	}

	err = latency_init(&latency, skel->maps.syscall_latency, num_cpus);
	if (err) {
		fprintf(stderr, "Failed to allocate latency buffers: %s\n",
			strerror(-err));
		goto out;
	}

	err = scheduler_start(&scheduler, pid, &pid_namespace, num_cpus);
	if (err) {
		fprintf(stderr, "Failed to start the scheduler programs: %s\n",
			strerror(-err));
		goto out;
	}

	/* Uses newer kernel features than the rest, so it is optional. */
	err = memory_start(&memory, pid, &pid_namespace, num_cpus);
	if (err)
		fprintf(stderr, "Page faults and memory are not available: %s\n",
			strerror(-err));

	if (watch_io) {
		err = io_start(&io, pid, &pid_namespace, num_cpus);
		if (err) {
			fprintf(stderr, "Failed to start the I/O programs: %s\n",
				strerror(-err));
			goto out;
		}
	}

	if (watch_blkio) {
		err = blkio_start(&blkio, num_cpus);
		if (err) {
			fprintf(stderr,
				"Failed to start the block I/O programs: %s\n",
				strerror(-err));
			goto out;
		}
	}

	err = alerts_start(&alerts, skel->maps.alerts, top);
	if (err) {
		fprintf(stderr, "Failed to open the alert ring buffer: %s\n",
			strerror(-err));
		goto out;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	fprintf(stderr, "Watching PID %ld; Ctrl-C to stop.\n", pid);

	clock_gettime(CLOCK_MONOTONIC, &next_sample);
	while (!stopping) {
		/* Print alerts as they come until the next sample is due. */
		next_sample.tv_sec += SAMPLE_INTERVAL_SEC;
		err = alerts_poll_until(&alerts, &next_sample);
		if (err) {
			fprintf(stderr, "Failed to read alerts: %s\n",
				strerror(-err));
			goto out;
		}
		if (stopping)
			break; /* don't emit a partial interval */

		/* Gone: print its last alerts and interval, then stop. */
		target_gone = kill(pid, 0) && errno == ESRCH;
		if (target_gone)
			alerts_flush(&alerts);

		err = read_totals(skel->maps.stats, per_cpu_stats, num_cpus,
				  &current);
		if (!err)
			err = latency_sample(&latency);
		if (!err)
			err = scheduler_sample(scheduler);
		if (!err && memory)
			err = memory_sample(memory);
		if (!err && io)
			err = io_sample(io);
		if (!err && blkio)
			err = blkio_sample(blkio);
		if (err) {
			fprintf(stderr, "Failed to read stats: %s\n",
				strerror(-err));
			goto out;
		}
		delta = current;
		stats_sub(&delta, &previous);
		previous = current;
		print_sample(pid, &delta, &latency, scheduler, memory, io,
			     blkio, &alerts);

		if (target_gone) {
			fprintf(stderr, "PID %ld has exited.\n", pid);
			break;
		}
		if (++samples == duration)
			break;
	}
	ret = 0;

out:
	alerts_stop(&alerts);
	blkio_stop(blkio);
	io_stop(io);
	memory_stop(memory);
	scheduler_stop(scheduler);
	latency_destroy(&latency);
	observer_bpf__destroy(skel);
	free(per_cpu_stats);
	return ret;
}
