#define _GNU_SOURCE
#include <fcntl.h>
#include <getopt.h>
#include <linux/futex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "ring.h"

static void usage(const char *program)
{
	fprintf(stderr,
		"Usage: %s [--wait=futex|poll] [--work=market-data|cpu-intensive]"
		" [--latency-file=FILE]\n",
		program);
	exit(EXIT_FAILURE);
}

struct options parse_options(int argc, char **argv)
{
	static const struct option names[] = {
		{"wait", required_argument, NULL, 'w'},
		{"work", required_argument, NULL, 'k'},
		{"latency-file", required_argument, NULL, 'l'},
		{0},
	};
	struct options options = {.wait = WAIT_FUTEX, .work = WORK_MARKET_DATA};
	int name;

	while ((name = getopt_long(argc, argv, "", names, NULL)) != -1) {
		if (name == 'w' && strcmp(optarg, "futex") == 0)
			options.wait = WAIT_FUTEX;
		else if (name == 'w' && strcmp(optarg, "poll") == 0)
			options.wait = WAIT_POLL;
		else if (name == 'k' && strcmp(optarg, "market-data") == 0)
			options.work = WORK_MARKET_DATA;
		else if (name == 'k' && strcmp(optarg, "cpu-intensive") == 0)
			options.work = WORK_CPU_INTENSIVE;
		else if (name == 'l')
			options.latency_path = optarg;
		else
			usage(argv[0]);
	}
	if (optind != argc)
		usage(argv[0]);
	return options;
}

static struct ring *map_ring(int flags)
{
	int fd = shm_open(SHM_OBJECT_NAME, flags, 0600);

	if (fd < 0) {
		perror("shm_open (the producer has to start first)");
		exit(EXIT_FAILURE);
	}
	if ((flags & O_CREAT) && ftruncate(fd, sizeof(struct ring)) < 0) {
		perror("ftruncate");
		exit(EXIT_FAILURE);
	}

	/* MAP_POPULATE: no page faults while messages are being passed. */
	struct ring *ring = mmap(NULL, sizeof(*ring), PROT_READ | PROT_WRITE,
				 MAP_SHARED | MAP_POPULATE, fd, 0);

	if (ring == MAP_FAILED) {
		perror("mmap");
		exit(EXIT_FAILURE);
	}
	close(fd);
	return ring;
}

struct ring *ring_create(void)
{
	shm_unlink(SHM_OBJECT_NAME); /* left over from a stopped run */
	return map_ring(O_CREAT | O_EXCL | O_RDWR);
}

struct ring *ring_open(void)
{
	struct ring *ring = map_ring(O_RDWR);

	shm_unlink(SHM_OBJECT_NAME); /* both sides have it mapped now */
	return ring;
}

void wait_for_change(struct position *position, uint32_t old_count, enum wait_mode mode)
{
	if (mode == WAIT_POLL) {
		while (atomic_load_explicit(&position->count, memory_order_acquire) == old_count)
			cpu_relax();
		return;
	}

	while (atomic_load_explicit(&position->count, memory_order_acquire) == old_count) {
		/*
		 * Announce the sleep first. The kernel then checks count again
		 * before it sleeps, so a change in between is never missed.
		 */
		atomic_store(&position->has_sleeper, true);
		syscall(SYS_futex, &position->count, FUTEX_WAIT, old_count, NULL, NULL, 0);
		atomic_store(&position->has_sleeper, false);
	}
}

void publish(struct position *position, uint32_t new_count, enum wait_mode mode)
{
	if (mode == WAIT_POLL) {
		atomic_store_explicit(&position->count, new_count, memory_order_release);
		return;
	}

	atomic_store(&position->count, new_count);
	if (atomic_load(&position->has_sleeper))
		syscall(SYS_futex, &position->count, FUTEX_WAKE, 1, NULL, NULL, 0);
}
