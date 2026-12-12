#include <errno.h>
#include <stdio.h>

#include "alerts.h"
#include "latency.h"
#include "observer.h"

#define NSEC_PER_USEC 1000.0
#define NSEC_PER_SEC 1000000000LL

static __s64 to_ns(const struct timespec *time)
{
	return time->tv_sec * NSEC_PER_SEC + time->tv_nsec;
}

/* Called by ring_buffer__poll() for each alert the kernel submitted. */
static int print_alert(void *ctx, void *data, size_t size)
{
	const struct alerts *alerts = ctx;
	const struct alert *alert = data;
	const char *name;
	__s64 time_ns;

	if (size < sizeof(*alert))
		return 0;

	name = syscall_name(alert->syscall);
	time_ns = alert->time_ns + alerts->realtime_offset_ns;
	printf("{\"alert\":\"slow_syscall\",\"timestamp\":%lld.%06lld",
	       time_ns / NSEC_PER_SEC, time_ns % NSEC_PER_SEC / 1000);
	printf(",\"tid\":%u", alert->tid);
	if (name)
		printf(",\"syscall\":\"%s\"", name);
	else
		printf(",\"syscall\":\"syscall_%u\"", alert->syscall);
	printf(",\"duration_us\":%.1f", alert->duration_ns / NSEC_PER_USEC);
	printf(",\"runnable_us\":%.1f", alert->runnable_ns / NSEC_PER_USEC);
	printf(",\"sleeps\":%llu", (unsigned long long)alert->sleeps);
	printf(",\"ret\":%lld}\n", (long long)alert->ret);
	fflush(stdout);
	return 0;
}

int alerts_start(struct alerts *alerts, const struct bpf_map *map)
{
	struct timespec realtime, monotonic;

	clock_gettime(CLOCK_REALTIME, &realtime);
	clock_gettime(CLOCK_MONOTONIC, &monotonic);
	alerts->realtime_offset_ns = to_ns(&realtime) - to_ns(&monotonic);

	alerts->buffer =
		ring_buffer__new(bpf_map__fd(map), print_alert, alerts, NULL);
	if (!alerts->buffer)
		return -errno;
	return 0;
}

void alerts_stop(struct alerts *alerts)
{
	ring_buffer__free(alerts->buffer);
	alerts->buffer = NULL;
}

int alerts_flush(struct alerts *alerts)
{
	return ring_buffer__consume(alerts->buffer);
}

int alerts_poll_until(struct alerts *alerts, const struct timespec *deadline)
{
	struct timespec now;
	__s64 left_ms;
	int err;

	for (;;) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		left_ms = (to_ns(deadline) - to_ns(&now)) / 1000000;
		if (left_ms <= 0)
			return 0;

		/* Sleeps until an alert arrives or the time is up. */
		err = ring_buffer__poll(alerts->buffer, left_ms);
		if (err == -EINTR)
			return 0; /* a signal: let the caller check why */
		if (err < 0)
			return err;
	}
}
