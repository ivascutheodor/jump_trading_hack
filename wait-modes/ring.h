/*
 * Ring buffer in shared memory for one producer and one consumer, with two ways
 * to wait for the other side:
 *
 *   WAIT_FUTEX: sleep in the kernel until the other side wakes us
 *   WAIT_POLL:  stay on the CPU and check again and again
 *
 * Everything else is the same in both modes, so they can be compared.
 */
#ifndef WAIT_MODES_RING_H
#define WAIT_MODES_RING_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define SHM_OBJECT_NAME "/shm-wait-modes"
#define RING_SLOTS 1024 /* power of two, so the counters may wrap around */
#define CACHE_LINE 64
#define SYMBOL_LENGTH 8

enum wait_mode { WAIT_FUTEX, WAIT_POLL };
enum work { WORK_MARKET_DATA, WORK_CPU_INTENSIVE };

struct options {
	enum wait_mode wait;
	enum work work;
	const char *latency_path; /* consumer only, may be NULL */
};

struct message {
	uint64_t sent_ns;
	uint32_t price;
	char symbol[SYMBOL_LENGTH];
};

/* Number of messages written or read so far. Only one side changes it. */
struct position {
	_Alignas(CACHE_LINE) _Atomic uint32_t count;
	/* The other side sleeps until count changes. Not used in WAIT_POLL. */
	_Alignas(CACHE_LINE) _Atomic bool has_sleeper;
};

struct ring {
	struct position written; /* changed by the producer */
	struct position read;	 /* changed by the consumer */
	_Alignas(CACHE_LINE) _Atomic bool consumer_ready;
	uint32_t total_messages; /* set before consumer_ready is checked */
	_Alignas(CACHE_LINE) struct message slots[RING_SLOTS];
};

/* Read --wait, --work and --latency-file. Ends the program if they are wrong. */
struct options parse_options(int argc, char **argv);

/* Map the ring. The producer creates it, so it has to start first. */
struct ring *ring_create(void);
struct ring *ring_open(void);

/* Return once position->count is no longer old_count. */
void wait_for_change(struct position *position, uint32_t old_count, enum wait_mode mode);

/* Make everything written before this call visible, and wake the other side. */
void publish(struct position *position, uint32_t new_count, enum wait_mode mode);

/* Tell the CPU that this is a waiting loop. */
static inline void cpu_relax(void)
{
#if defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(__aarch64__)
	__asm__ volatile("yield");
#endif
}

static inline uint64_t now_ns(void)
{
	struct timespec time;

	clock_gettime(CLOCK_MONOTONIC, &time);
	return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

#endif
