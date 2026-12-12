#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/types.h>
#include <bpf/libbpf.h>

#include "latency.h"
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

static volatile sig_atomic_t stopping;

static void on_signal(int sign)
{
	(void)sign;
	stopping = 1;
}

static int parse_pid(const char *str, pid_t *pid)
{
	char *end;
	long val;

	errno = 0;
	val = strtol(str, &end, 10);
	if (errno || end == str || *end || val <= 0 || val > INT_MAX)
		return -1;

	*pid = (pid_t)val;
	return 0;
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

/*
 * Create the message age histogram before the target runs. Creating it from
 * BPF needs an atomic per-CPU allocation, which can fail for a while; one test
 * run lost half of its messages that way.
 */
static int create_message_age(const struct bpf_map *latency_map, int num_cpus)
{
	struct syscall_latency *zeros;
	__u32 key = MESSAGE_AGE_KEY;
	int err;

	zeros = calloc(num_cpus, sizeof(*zeros));
	if (!zeros)
		return -ENOMEM;

	err = bpf_map__update_elem(latency_map, &key, sizeof(key), zeros,
				   num_cpus * sizeof(*zeros), BPF_NOEXIST);
	free(zeros);
	return err;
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
			 const struct scheduler_reader *scheduler)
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
	printf(",\"syscall_duration_histogram\":[");
	for (bucket = 0; bucket < SYSCALL_HIST_BUCKETS; bucket++)
		printf("%s%llu", bucket ? "," : "",
			   (unsigned long long)stats->duration_hist[bucket]);
	printf("],\"syscalls\":");
	latency_print(latency);
	printf(",\"scheduler\":");
	scheduler_print(scheduler);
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
	struct observer_bpf *skel = NULL;
	struct stat pid_namespace;
	int ret = 1;
	int num_cpus;
	pid_t pid;
	int err;

	/* The optional layout turns on the message age, for socket workloads. */
	if (argc == 3)
		layout = find_layout(argv[2]);
	if (argc < 2 || argc > 3 || parse_pid(argv[1], &pid) ||
	    (argc == 3 && !layout)) {
		fprintf(stderr, "Usage: %s PID [unix|net]\n", argv[0]);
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

	err = observer_bpf__load(skel);
	if (!err)
		err = observer_bpf__attach(skel);
	if (err) {
		fprintf(stderr, "Failed to load/attach BPF programs: %s\n",
			strerror(-err));
		goto out;
	}

	if (layout) {
		err = create_message_age(skel->maps.syscall_latency, num_cpus);
		if (err) {
			fprintf(stderr, "Failed to create message_age: %s\n",
				strerror(-err));
			goto out;
		}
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

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	fprintf(stderr, "Watching PID %d; Ctrl-C to stop.\n", pid);

	while (!stopping) {
		sleep(SAMPLE_INTERVAL_SEC);
		if (stopping)
			break; /* don't emit a partial interval */

		err = read_totals(skel->maps.stats, per_cpu_stats, num_cpus,
				  &current);
		if (!err)
			err = latency_sample(&latency);
		if (!err)
			err = scheduler_sample(scheduler);
		if (err) {
			fprintf(stderr, "Failed to read stats: %s\n",
				strerror(-err));
			goto out;
		}
		delta = current;
		stats_sub(&delta, &previous);
		previous = current;
		print_sample(pid, &delta, &latency, scheduler);
	}
	ret = 0;

out:
	scheduler_stop(scheduler);
	latency_destroy(&latency);
	observer_bpf__destroy(skel);
	free(per_cpu_stats);
	return ret;
}
