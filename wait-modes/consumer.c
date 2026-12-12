/*
 * Takes messages from the ring, measures how long each one was on its way, and
 * does the work of the market-data or the cpu-intensive consumer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ring.h"

#define PRICE_SLOTS 1024 /* for the 200 symbols of the input file */
#define COLLATZ_BATCH 5000 /* as in cpu-intensive/shm */

static struct price {
	char symbol[SYMBOL_LENGTH];
	uint32_t price;
} prices[PRICE_SLOTS];

/* The work of market-data: remember the last price of each symbol. */
static void store_price(const struct message *message)
{
	uint32_t slot = 2166136261; /* FNV-1a hash */

	for (const char *letter = message->symbol; *letter; letter++)
		slot = (slot ^ (unsigned char)*letter) * 16777619;

	for (uint32_t tries = 0; tries < PRICE_SLOTS; tries++, slot++) {
		struct price *entry = &prices[slot % PRICE_SLOTS];

		if (entry->symbol[0] == '\0')
			memcpy(entry->symbol, message->symbol, SYMBOL_LENGTH);
		if (strcmp(entry->symbol, message->symbol) == 0) {
			entry->price = message->price;
			return;
		}
	}
	fprintf(stderr, "Too many symbols\n");
	exit(EXIT_FAILURE);
}

/* The work of cpu-intensive: the same calculation as collatz_cpu_work(). */
static uint32_t count_collatz_steps(uint32_t seed)
{
	uint32_t steps = 0;

	for (uint32_t offset = 1; offset <= COLLATZ_BATCH; offset++)
		for (uint64_t n = (uint64_t)seed + offset + 100000; n > 1; steps++)
			n = n % 2 == 0 ? n / 2 : 3 * n + 1;
	return steps;
}

static int compare(const void *first, const void *second)
{
	const uint64_t a = *(const uint64_t *)first, b = *(const uint64_t *)second;

	return (a > b) - (a < b);
}

/* Write the percentiles as one JSON object. Sorts latencies. */
static void report_latencies(uint64_t *latencies, uint32_t count, const char *path)
{
	FILE *file = path ? fopen(path, "w") : stdout;

	if (!file) {
		perror(path);
		exit(EXIT_FAILURE);
	}
	qsort(latencies, count, sizeof(*latencies), compare);
	fprintf(file,
		"{\"messages\":%u,\"p50_ns\":%lu,\"p90_ns\":%lu,\"p99_ns\":%lu,"
		"\"p999_ns\":%lu,\"max_ns\":%lu}\n",
		count, latencies[count / 2], latencies[count / 10 * 9],
		latencies[count / 100 * 99], latencies[count / 1000 * 999],
		latencies[count - 1]);
	if (path)
		fclose(file);
}

int main(int argc, char **argv)
{
	const struct options options = parse_options(argc, argv);
	struct ring *ring = ring_open();
	const uint32_t total = ring->total_messages;
	uint64_t *latencies = malloc(total * sizeof(*latencies));
	volatile uint32_t steps; /* volatile: the result is not used, but must be computed */

	if (!latencies) {
		fprintf(stderr, "Out of memory\n");
		return EXIT_FAILURE;
	}
	/* Touch the memory now, not while messages arrive. */
	for (uint32_t i = 0; i < total; i++)
		latencies[i] = 1;
	atomic_store(&ring->consumer_ready, true);

	for (uint32_t read = 0; read < total; read++) {
		/* The ring is empty while the producer has written what we have read. */
		wait_for_change(&ring->written, read, options.wait);

		const struct message message = ring->slots[read % RING_SLOTS];

		latencies[read] = now_ns() - message.sent_ns;
		publish(&ring->read, read + 1, options.wait);

		if (options.work == WORK_CPU_INTENSIVE)
			steps = count_collatz_steps(message.price);
		else
			store_price(&message);
	}
	(void)steps;

	report_latencies(latencies, total, options.latency_path);
	free(latencies);
	return EXIT_SUCCESS;
}
