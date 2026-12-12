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

/* Print the JSON fields of one alert, without the braces. */
static void print_fields(const struct alerts *alerts,
			 const struct alert *alert)
{
	const char *name = syscall_name(alert->syscall);
	__s64 time_ns = alert->time_ns + alerts->realtime_offset_ns;
	__u64 i;

	printf("\"timestamp\":%lld.%06lld", time_ns / NSEC_PER_SEC,
	       time_ns % NSEC_PER_SEC / 1000);
	printf(",\"tid\":%u", alert->tid);
	if (name)
		printf(",\"syscall\":\"%s\"", name);
	else
		printf(",\"syscall\":\"syscall_%u\"", alert->syscall);
	printf(",\"duration_us\":%.1f", alert->duration_ns / NSEC_PER_USEC);
	printf(",\"runnable_us\":%.1f", alert->runnable_ns / NSEC_PER_USEC);
	printf(",\"sleeps\":%llu", (unsigned long long)alert->sleeps);
	printf(",\"ret\":%lld", (long long)alert->ret);

	printf(",\"stack\":[");
	for (i = 0; i < alert->stack_depth && i < ALERT_STACK_DEPTH; i++)
		printf("%s\"0x%llx\"", i ? "," : "",
		       (unsigned long long)alert->stack[i]);
	printf("]");
}

/* Keep the alert if it is one of the top_size slowest of this interval. */
static void add_to_top(struct alerts *alerts, const struct alert *alert)
{
	int i = alerts->top_count;

	if (alerts->top_size == 0)
		return;

	if (i == alerts->top_size) {
		/* Full: drop the fastest, if this call is slower. */
		if (alert->duration_ns <= alerts->top[i - 1].duration_ns)
			return;
		i--;
	} else {
		alerts->top_count++;
	}

	/* Move faster calls down one place, so the array stays sorted. */
	while (i > 0 && alerts->top[i - 1].duration_ns < alert->duration_ns) {
		alerts->top[i] = alerts->top[i - 1];
		i--;
	}
	alerts->top[i] = *alert;
}

/* Called by ring_buffer__poll() for each alert the kernel submitted. */
static int on_alert(void *ctx, void *data, size_t size)
{
	struct alerts *alerts = ctx;
	const struct alert *alert = data;

	if (size < sizeof(*alert))
		return 0;

	printf("{\"alert\":\"slow_syscall\",");
	print_fields(alerts, alert);
	printf("}\n");
	fflush(stdout);

	add_to_top(alerts, alert);
	return 0;
}

void alerts_print_top(struct alerts *alerts)
{
	int i;

	printf("[");
	for (i = 0; i < alerts->top_count; i++) {
		printf("%s{", i ? "," : "");
		print_fields(alerts, &alerts->top[i]);
		printf("}");
	}
	printf("]");

	alerts->top_count = 0; /* start the next interval empty */
}

int alerts_start(struct alerts *alerts, const struct bpf_map *map,
		 int top_size)
{
	struct timespec realtime, monotonic;

	alerts->top_size = top_size;
	alerts->top_count = 0;

	clock_gettime(CLOCK_REALTIME, &realtime);
	clock_gettime(CLOCK_MONOTONIC, &monotonic);
	alerts->realtime_offset_ns = to_ns(&realtime) - to_ns(&monotonic);

	alerts->buffer =
		ring_buffer__new(bpf_map__fd(map), on_alert, alerts, NULL);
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
