#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>

#include "latency.h"
#include "syscall_names.h"

#define NSEC_PER_USEC 1000.0
#define NUM_NAMES (sizeof(syscall_names) / sizeof(syscall_names[0]))

int latency_init(struct latency_reader *reader, const struct bpf_map *map,
		 int num_cpus)
{
	reader->map = map;
	reader->num_cpus = num_cpus;
	reader->per_cpu = calloc(num_cpus, sizeof(*reader->per_cpu));
	reader->previous = calloc(MAX_SYSCALLS, sizeof(*reader->previous));
	reader->interval = calloc(MAX_SYSCALLS, sizeof(*reader->interval));

	if (!reader->per_cpu || !reader->previous || !reader->interval) {
		latency_destroy(reader);
		return -ENOMEM;
	}
	return 0;
}

void latency_destroy(struct latency_reader *reader)
{
	free(reader->per_cpu);
	free(reader->previous);
	free(reader->interval);
	memset(reader, 0, sizeof(*reader));
}

int latency_sample(struct latency_reader *reader)
{
	__u32 syscall, bucket;
	int cpu, err;

	memset(reader->interval, 0, MAX_SYSCALLS * sizeof(*reader->interval));

	for (syscall = 0; syscall < MAX_SYSCALLS; syscall++) {
		struct syscall_latency *previous = &reader->previous[syscall];
		struct syscall_latency *interval = &reader->interval[syscall];

		err = bpf_map__lookup_elem(
			reader->map, &syscall, sizeof(syscall), reader->per_cpu,
			reader->num_cpus * sizeof(*reader->per_cpu), 0);
		if (err == -ENOENT)
			continue; /* the process never made this call */
		if (err)
			return err;

		for (bucket = 0; bucket < LATENCY_BUCKETS; bucket++) {
			__u64 total = 0;

			for (cpu = 0; cpu < reader->num_cpus; cpu++)
				total += reader->per_cpu[cpu].buckets[bucket];

			interval->buckets[bucket] =
				total - previous->buckets[bucket];
			previous->buckets[bucket] = total;
		}
	}
	return 0;
}

/* Longest duration that fits in a bucket. Inverse of latency_bucket(). */
static __u64 bucket_upper_ns(__u32 bucket)
{
	__u32 shift, part;

	if (bucket < LATENCY_PARTS)
		return bucket;

	shift = bucket / LATENCY_PARTS - 1;
	part = bucket % LATENCY_PARTS;
	return ((LATENCY_PARTS + part + 1ULL) << shift) - 1;
}

/* Duration that `percent` of the calls did not exceed, in microseconds. */
static double percentile_us(const struct syscall_latency *latency, __u64 count,
			    unsigned int percent)
{
	__u64 rank = (count * percent + 99) / 100; /* rounded up */
	__u64 seen = 0;
	__u32 bucket;

	for (bucket = 0; bucket < LATENCY_BUCKETS; bucket++) {
		seen += latency->buckets[bucket];
		if (seen >= rank)
			break;
	}
	return bucket_upper_ns(bucket) / NSEC_PER_USEC;
}

static __u64 count_calls(const struct syscall_latency *latency)
{
	__u64 count = 0;
	__u32 bucket;

	for (bucket = 0; bucket < LATENCY_BUCKETS; bucket++)
		count += latency->buckets[bucket];
	return count;
}

void latency_print_percentiles(const struct syscall_latency *latency)
{
	__u64 count = count_calls(latency);

	if (count == 0) {
		printf("\"count\":0");
		return;
	}
	printf("\"count\":%llu", (unsigned long long)count);
	printf(",\"p50_us\":%.1f", percentile_us(latency, count, 50));
	printf(",\"p90_us\":%.1f", percentile_us(latency, count, 90));
	printf(",\"p99_us\":%.1f", percentile_us(latency, count, 99));
	printf(",\"max_us\":%.1f", percentile_us(latency, count, 100));
}

const char *syscall_name(__u32 syscall)
{
	if (syscall < NUM_NAMES)
		return syscall_names[syscall];
	return NULL;
}

static void print_name(__u32 syscall)
{
	const char *name = syscall_name(syscall);

	if (syscall == MESSAGE_AGE_KEY)
		printf("{\"name\":\"message_age\"");
	else if (name)
		printf("{\"name\":\"%s\"", name);
	else
		printf("{\"name\":\"syscall_%u\"", syscall);
}

void latency_print(const struct latency_reader *reader)
{
	const char *separator = "";
	__u32 syscall;

	printf("[");
	for (syscall = 0; syscall < MAX_SYSCALLS; syscall++) {
		const struct syscall_latency *latency =
			&reader->interval[syscall];

		if (count_calls(latency) == 0)
			continue;

		printf("%s", separator);
		print_name(syscall);
		printf(",");
		latency_print_percentiles(latency);
		printf("}");
		separator = ",";
	}
	printf("]");
}

void latency_print_buckets(const struct latency_reader *reader)
{
	const char *separator = "";
	__u32 syscall, bucket;

	printf("[");
	for (bucket = 0; bucket < LATENCY_BUCKETS; bucket++) {
		__u64 count = 0;

		for (syscall = 0; syscall < MAX_SYSCALLS; syscall++)
			if (syscall != MESSAGE_AGE_KEY)
				count += reader->interval[syscall].buckets[bucket];
		if (count == 0)
			continue;
		printf("%s[%u,%llu]", separator, bucket, (unsigned long long)count);
		separator = ",";
	}
	printf("]");
}
