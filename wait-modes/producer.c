/*
 * Sends price updates at a fixed rate. Like a market, it does not wait for the
 * consumer to be done with the previous message, unless the ring is full.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ring.h"

#define UPDATES_FILE "../market-data/updates__10k.txt"
#define MAX_UPDATES 10000

/* About 10 seconds in both cases. */
static const struct pace {
	uint32_t messages;
	uint64_t interval_ns;
} paces[] = {
	[WORK_MARKET_DATA] = {100000, 100 * 1000},
	[WORK_CPU_INTENSIVE] = {5000, 2000 * 1000},
};

static size_t read_updates(struct message *updates)
{
	FILE *file = fopen(UPDATES_FILE, "r");
	size_t count = 0;

	if (!file) {
		perror(UPDATES_FILE);
		exit(EXIT_FAILURE);
	}
	while (count < MAX_UPDATES &&
	       fscanf(file, "%7s %u", updates[count].symbol, &updates[count].price) == 2)
		count++;
	fclose(file);
	if (count == 0) {
		fprintf(stderr, "%s has no updates\n", UPDATES_FILE);
		exit(EXIT_FAILURE);
	}
	return count;
}

int main(int argc, char **argv)
{
	static struct message updates[MAX_UPDATES];
	const struct options options = parse_options(argc, argv);
	const struct pace pace = paces[options.work];
	const size_t update_count = read_updates(updates);
	struct ring *ring = ring_create();

	ring->total_messages = pace.messages;
	while (!atomic_load(&ring->consumer_ready))
		usleep(1000);

	uint64_t send_at = now_ns();

	for (uint32_t written = 0; written < pace.messages; written++) {
		struct message *slot = &ring->slots[written % RING_SLOTS];

		/* Both modes keep the rate this way, so that only the consumer differs. */
		while (now_ns() < send_at)
			cpu_relax();
		send_at += pace.interval_ns;

		/* The ring is full while the slot still holds an unread message. */
		wait_for_change(&ring->read, written - RING_SLOTS, options.wait);

		*slot = updates[written % update_count];
		slot->sent_ns = now_ns();
		publish(&ring->written, written + 1, options.wait);
	}

	printf("[producer]: Sent %u messages.\n", pace.messages);
	return EXIT_SUCCESS;
}
