#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <linux/types.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "io.h"
#include "io_stats.h" /* before the skeleton, which uses its types */
#include "io.skel.h"

#define NSEC_PER_USEC 1000.0

static const char *const operation_names[NUM_IO_OPERATIONS] = {
	[IO_READ] = "read",
	[IO_WRITE] = "write",
	[IO_SYNC] = "fsync",
};

struct resource {
	struct resource_key key;
	struct resource_info info;
	struct resource_stats previous; /* totals at the last sample */
	struct resource_stats interval; /* changes since the last sample */
};

struct io_reader {
	struct io_bpf *skel;
	int num_cpus;
	struct resource_stats *per_cpu; /* buffer for one read of the map */
	struct resource *resources;	/* in the order they were first seen */
	int num_resources;
};

int io_start(struct io_reader **result, pid_t pid,
	     const struct stat *pid_namespace, int num_cpus)
{
	struct io_reader *reader;
	int err = -ENOMEM;

	reader = calloc(1, sizeof(*reader));
	if (!reader)
		return -ENOMEM;

	reader->num_cpus = num_cpus;
	reader->per_cpu = calloc(num_cpus, sizeof(*reader->per_cpu));
	reader->resources = calloc(MAX_RESOURCES, sizeof(*reader->resources));
	if (!reader->per_cpu || !reader->resources)
		goto fail;

	reader->skel = io_bpf__open();
	if (!reader->skel) {
		err = -errno;
		goto fail;
	}
	reader->skel->rodata->target_tgid = pid;
	reader->skel->rodata->namespace_ino = pid_namespace->st_ino;

	err = io_bpf__load(reader->skel);
	if (!err)
		err = io_bpf__attach(reader->skel);
	if (err)
		goto fail;

	*result = reader;
	return 0;

fail:
	io_stop(reader);
	return err;
}

void io_stop(struct io_reader *reader)
{
	if (!reader)
		return;
	io_bpf__destroy(reader->skel);
	free(reader->per_cpu);
	free(reader->resources);
	free(reader);
}

static struct resource *find_resource(struct io_reader *reader,
				      const struct resource_key *key)
{
	struct resource *resource;
	int i;

	for (i = 0; i < reader->num_resources; i++)
		if (!memcmp(&reader->resources[i].key, key, sizeof(*key)))
			return &reader->resources[i];
	if (reader->num_resources == MAX_RESOURCES)
		return NULL;

	resource = &reader->resources[reader->num_resources];
	if (bpf_map__lookup_elem(reader->skel->maps.resources, key, sizeof(*key),
				 &resource->info, sizeof(resource->info), 0))
		return NULL;
	resource->key = *key;
	reader->num_resources++;
	return resource;
}

static void counters_add(struct io_counters *total,
			 const struct io_counters *counters)
{
	total->calls += counters->calls;
	total->errors += counters->errors;
	total->buffers += counters->buffers;
	total->bytes += counters->bytes;
	total->time_ns += counters->time_ns;
}

static void counters_sub(struct io_counters *total,
			 const struct io_counters *previous)
{
	total->calls -= previous->calls;
	total->errors -= previous->errors;
	total->buffers -= previous->buffers;
	total->bytes -= previous->bytes;
	total->time_ns -= previous->time_ns;
}

static int sample_resource(struct io_reader *reader,
			   const struct resource_key *key)
{
	struct resource *resource = find_resource(reader, key);
	struct resource_stats total = {0};
	int cpu, operation, err;

	if (!resource)
		return 0; /* still being added; the next sample will see it */
	err = bpf_map__lookup_elem(reader->skel->maps.io_stats, key, sizeof(*key),
				   reader->per_cpu,
				   reader->num_cpus * sizeof(*reader->per_cpu), 0);
	if (err)
		return err;

	for (operation = 0; operation < NUM_IO_OPERATIONS; operation++) {
		for (cpu = 0; cpu < reader->num_cpus; cpu++)
			counters_add(&total.operations[operation],
				     &reader->per_cpu[cpu].operations[operation]);
		resource->interval.operations[operation] =
			total.operations[operation];
		counters_sub(&resource->interval.operations[operation],
			     &resource->previous.operations[operation]);
	}
	resource->previous = total;
	return 0;
}

int io_sample(struct io_reader *reader)
{
	const struct bpf_map *map = reader->skel->maps.io_stats;
	struct resource_key key, *previous_key = NULL;
	int err;

	while (!(err = bpf_map__get_next_key(map, previous_key, &key,
					     sizeof(key)))) {
		err = sample_resource(reader, &key);
		if (err)
			return err;
		previous_key = &key;
	}
	return err == -ENOENT ? 0 : err; /* ENOENT: there are no more keys */
}

static const char *resource_type(const struct resource_info *info)
{
	if (S_ISREG(info->mode))
		return "file";
	if (S_ISFIFO(info->mode))
		return "pipe";
	if (S_ISCHR(info->mode) || S_ISBLK(info->mode))
		return "device";
	if (!S_ISSOCK(info->mode))
		return "other";
	if (info->family == AF_UNIX)
		return "unix_socket";
	if (info->family == AF_INET || info->family == AF_INET6)
		return "inet_socket";
	return "socket";
}

/* File names may contain any character, also the ones JSON does not allow. */
static void print_name(const char *name)
{
	printf(",\"name\":\"");
	for (; *name; name++) {
		if (*name == '"' || *name == '\\')
			printf("\\%c", *name);
		else if ((unsigned char)*name < ' ')
			printf("\\u%04x", *name);
		else
			putchar(*name);
	}
	printf("\"");
}

static void print_resource(const struct resource *resource)
{
	const struct resource_info *info = &resource->info;
	int operation;

	printf("{\"fd\":%d,\"type\":\"%s\"", resource->key.fd, resource_type(info));
	if (info->name[0])
		print_name(info->name);
	if (info->local_port)
		printf(",\"local_port\":%u,\"remote_port\":%u", info->local_port,
		       info->remote_port);

	for (operation = 0; operation < NUM_IO_OPERATIONS; operation++) {
		const struct io_counters *counters =
			&resource->interval.operations[operation];

		if (counters->calls == 0)
			continue;
		printf(",\"%s\":{\"calls\":%llu,\"errors\":%llu",
		       operation_names[operation],
		       (unsigned long long)counters->calls,
		       (unsigned long long)counters->errors);
		if (operation != IO_SYNC)
			printf(",\"buffers\":%llu,\"bytes\":%llu",
			       (unsigned long long)counters->buffers,
			       (unsigned long long)counters->bytes);
		printf(",\"time_us\":%.1f}", counters->time_ns / NSEC_PER_USEC);
	}
	printf("}");
}

static bool was_used(const struct resource *resource)
{
	int operation;

	for (operation = 0; operation < NUM_IO_OPERATIONS; operation++)
		if (resource->interval.operations[operation].calls)
			return true;
	return false;
}

void io_print(const struct io_reader *reader)
{
	const char *separator = "";
	int i;

	printf("[");
	for (i = 0; i < reader->num_resources; i++) {
		if (!was_used(&reader->resources[i]))
			continue;
		printf("%s", separator);
		print_resource(&reader->resources[i]);
		separator = ",";
	}
	printf("]");
	if (reader->skel->bss->lost_calls)
		printf(",\"io_lost_calls\":%llu",
		       (unsigned long long)reader->skel->bss->lost_calls);
}
