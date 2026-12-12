#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/types.h>
#include <bpf/libbpf.h>

#include "blkio.h"
#include "blkio_stats.h" /* before the skeleton, which uses its types */
#include "blkio.skel.h"
#include "latency.h"

static const char *const operation_names[NUM_BLKIO_OPERATIONS] = {
	[BLKIO_READ] = "read",
	[BLKIO_WRITE] = "write",
	[BLKIO_FLUSH] = "flush",
	[BLKIO_OTHER] = "other",
};

struct blkio_reader {
	struct blkio_bpf *skel;
	int num_cpus;
	struct blkio_stats *per_cpu; /* buffer for one read of the map */
	struct blkio_stats previous; /* totals at the last sample */
	struct blkio_stats interval; /* changes since the last sample */
};

int blkio_start(struct blkio_reader **result, int num_cpus)
{
	struct blkio_reader *reader;
	int err;

	reader = calloc(1, sizeof(*reader));
	if (!reader)
		return -ENOMEM;

	reader->num_cpus = num_cpus;
	reader->per_cpu = calloc(num_cpus, sizeof(*reader->per_cpu));
	if (!reader->per_cpu) {
		err = -ENOMEM;
		goto fail;
	}

	reader->skel = blkio_bpf__open_and_load();
	if (!reader->skel) {
		err = -errno;
		goto fail;
	}
	err = blkio_bpf__attach(reader->skel);
	if (err)
		goto fail;

	*result = reader;
	return 0;

fail:
	blkio_stop(reader);
	return err;
}

void blkio_stop(struct blkio_reader *reader)
{
	if (!reader)
		return;
	blkio_bpf__destroy(reader->skel);
	free(reader->per_cpu);
	free(reader);
}

int blkio_sample(struct blkio_reader *reader)
{
	struct blkio_stats total = {0};
	__u32 key = 0;
	int cpu, op, bucket, err;

	/* One lookup on a per-CPU map returns one entry for every CPU. */
	err = bpf_map__lookup_elem(reader->skel->maps.stats, &key, sizeof(key),
				   reader->per_cpu,
				   reader->num_cpus * sizeof(*reader->per_cpu),
				   0);
	if (err)
		return err;

	for (cpu = 0; cpu < reader->num_cpus; cpu++) {
		const struct blkio_stats *cpu_stats = &reader->per_cpu[cpu];

		for (op = 0; op < NUM_BLKIO_OPERATIONS; op++) {
			for (bucket = 0; bucket < LATENCY_BUCKETS; bucket++)
				total.latency[op].buckets[bucket] +=
					cpu_stats->latency[op].buckets[bucket];
			total.bytes[op] += cpu_stats->bytes[op];
		}
	}

	for (op = 0; op < NUM_BLKIO_OPERATIONS; op++) {
		for (bucket = 0; bucket < LATENCY_BUCKETS; bucket++)
			reader->interval.latency[op].buckets[bucket] =
				total.latency[op].buckets[bucket] -
				reader->previous.latency[op].buckets[bucket];
		reader->interval.bytes[op] =
			total.bytes[op] - reader->previous.bytes[op];
	}
	reader->previous = total;
	return 0;
}

void blkio_print(const struct blkio_reader *reader)
{
	int op;

	printf("{");
	for (op = 0; op < NUM_BLKIO_OPERATIONS; op++) {
		printf("%s\"%s\":{", op ? "," : "", operation_names[op]);
		latency_print_percentiles(&reader->interval.latency[op]);
		printf(",\"bytes\":%llu}",
		       (unsigned long long)reader->interval.bytes[op]);
	}
	printf(",\"lost_requests\":%llu}",
	       (unsigned long long)reader->skel->bss->lost_requests);
}
