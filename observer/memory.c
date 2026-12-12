#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/types.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "latency.h"
#include "memory.h"
#include "memory_stats.h" /* before the skeleton, which uses its types */
#include "memory.skel.h"

struct memory_reader {
	struct memory_bpf *skel;
	int num_cpus;
	struct fault_stats *per_cpu; /* buffer for one read of the map */
	struct fault_stats previous; /* totals at the last sample */
	struct fault_stats interval; /* faults since the last sample */
};

int memory_start(struct memory_reader **result, pid_t pid,
		 const struct stat *pid_namespace, int num_cpus)
{
	struct memory_reader *reader;
	int err = -ENOMEM;

	reader = calloc(1, sizeof(*reader));
	if (!reader)
		return -ENOMEM;

	reader->num_cpus = num_cpus;
	reader->per_cpu = calloc(num_cpus, sizeof(*reader->per_cpu));
	if (!reader->per_cpu)
		goto fail;

	reader->skel = memory_bpf__open();
	if (!reader->skel) {
		err = -errno;
		goto fail;
	}
	reader->skel->rodata->target_tgid = pid;
	reader->skel->rodata->namespace_ino = pid_namespace->st_ino;
	reader->skel->rodata->num_cpus = num_cpus;

	err = memory_bpf__load(reader->skel);
	if (!err)
		err = memory_bpf__attach(reader->skel);
	if (err)
		goto fail;

	*result = reader;
	return 0;

fail:
	memory_stop(reader);
	return err;
}

void memory_stop(struct memory_reader *reader)
{
	if (!reader)
		return;
	memory_bpf__destroy(reader->skel);
	free(reader->per_cpu);
	free(reader);
}

/* Reading the iterator runs read_memory() in the kernel, which sets bss. */
static int update_resident_pages(struct memory_reader *reader)
{
	int iterator = bpf_iter_create(
		bpf_link__fd(reader->skel->links.read_memory));
	char unused[64];
	ssize_t size;

	if (iterator < 0)
		return -errno;
	do
		size = read(iterator, unused, sizeof(unused));
	while (size > 0 || (size < 0 && (errno == EINTR || errno == EAGAIN)));
	close(iterator);
	return size < 0 ? -errno : 0;
}

int memory_sample(struct memory_reader *reader)
{
	__u32 key = 0, bucket;
	int cpu, type, err;

	err = update_resident_pages(reader);
	if (err)
		return err;
	err = bpf_map__lookup_elem(reader->skel->maps.faults, &key, sizeof(key),
				   reader->per_cpu,
				   reader->num_cpus * sizeof(*reader->per_cpu), 0);
	if (err)
		return err;

	for (type = 0; type < NUM_FAULT_TYPES; type++) {
		for (bucket = 0; bucket < LATENCY_BUCKETS; bucket++) {
			__u64 *previous =
				&reader->previous.durations[type].buckets[bucket];
			__u64 total = 0;

			for (cpu = 0; cpu < reader->num_cpus; cpu++)
				total += reader->per_cpu[cpu]
						 .durations[type]
						 .buckets[bucket];
			reader->interval.durations[type].buckets[bucket] =
				total - *previous;
			*previous = total;
		}
	}
	return 0;
}

void memory_print(const struct memory_reader *reader)
{
	const struct resident_pages *pages = &reader->skel->bss->resident;
	const long page_kb = sysconf(_SC_PAGESIZE) / 1024;

	printf("{\"rss_kb\":%lld",
	       (long long)(pages->file + pages->anonymous + pages->shared) * page_kb);
	printf(",\"file_kb\":%lld", (long long)pages->file * page_kb);
	printf(",\"anonymous_kb\":%lld", (long long)pages->anonymous * page_kb);
	printf(",\"shared_kb\":%lld", (long long)pages->shared * page_kb);
	printf(",\"minor_faults\":{");
	latency_print_percentiles(&reader->interval.durations[FAULT_MINOR]);
	printf("},\"major_faults\":{");
	latency_print_percentiles(&reader->interval.durations[FAULT_MAJOR]);
	printf("}}");
}
