#include "vmlinux.h"
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_helpers.h>
#include "latency.bpf.h"
#include "observer.h"

#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL
#define NSEC_PER_SEC 1000000000ULL

char LICENSE[] SEC("license") = "Dual BSD/GPL";

/* Target PID and the PID namespace it belongs to; set before load. */
const volatile __u32 target_tgid;
const volatile __u64 namespace_dev;
const volatile __u64 namespace_ino;

/*
 * Size of the messages the target receives and where the producer put its
 * timestamp in them; set before load. Message age is off when the size is 0.
 */
const volatile __u32 message_size;
const volatile __u32 timestamp_offset;

/* System calls that take longer are sent to user space; 0 turns alerts off. */
const volatile __u64 alert_threshold_ns;

/* Syscall entry state per thread */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u64); /* pid_tgid */
	__type(value, struct syscall_entry);
} syscall_start SEC(".maps");

/* Slow system calls, one struct alert each, read by user space as they come */
struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 256 * 1024); /* bytes */
} alerts SEC(".maps");

/* Buffer of the recvfrom() that starts a new message, per thread */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u64);   /* pid_tgid */
	__type(value, __u64); /* user-space address of the buffer */
} recv_buffer SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct syscall_stats);
} stats SEC(".maps");

/*
 * Latency histogram per system call, added the first time it is made. The
 * memory is allocated at load: allocating it in a hook can fail.
 */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_HASH);
	__uint(max_entries, MAX_SYSCALLS);
	__type(key, __u32); /* syscall number */
	__type(value, struct syscall_latency);
} syscall_latency SEC(".maps");

/* Too big for the 512-byte BPF stack */
static const struct syscall_latency empty_latency;

/*
 * bpf_get_current_pid_tgid() returns global PIDs. They differ from the PIDs
 * user space sees inside a PID namespace (containers, WSL), so compare the
 * PID as seen from the observer's own namespace.
 */
static __always_inline bool is_target(void)
{
	struct bpf_pidns_info pid_info = {};

	if (bpf_get_ns_current_pid_tgid(namespace_dev, namespace_ino, &pid_info,
					sizeof(pid_info)))
		return false;

	return pid_info.tgid == target_tgid;
}

static __always_inline struct syscall_stats *this_cpu_stats(void)
{
	__u32 key = 0;

	return bpf_map_lookup_elem(&stats, &key);
}

static __always_inline __u32 duration_bucket(__u64 duration_ns)
{
	/* Buckets: <10us, <100us, <1ms, <10ms, >=10ms. */
	if (duration_ns < 10 * NSEC_PER_USEC)
		return 0;
	if (duration_ns < 100 * NSEC_PER_USEC)
		return 1;
	if (duration_ns < NSEC_PER_MSEC)
		return 2;
	if (duration_ns < 10 * NSEC_PER_MSEC)
		return 3;
	return 4;
}

static __always_inline void record_latency(__u32 syscall, __u64 duration_ns)
{
	struct syscall_latency *latency;
	__u32 bucket;

	if (syscall >= MAX_SYSCALLS)
		return;

	latency = bpf_map_lookup_elem(&syscall_latency, &syscall);
	if (!latency) {
		bpf_map_update_elem(&syscall_latency, &syscall, &empty_latency,
				    BPF_NOEXIST);
		latency = bpf_map_lookup_elem(&syscall_latency, &syscall);
		if (!latency)
			return;
	}

	bucket = latency_bucket(duration_ns);
	if (bucket < LATENCY_BUCKETS) /* the verifier needs this bound */
		latency->buckets[bucket]++;
}

/*
 * The kernel counts, for each thread, the time it waited for a CPU and how
 * often it went to sleep. The change during a call says where the time went.
 */
static __always_inline void read_scheduler_counters(struct syscall_entry *entry)
{
	struct task_struct *task = (struct task_struct *)bpf_get_current_task();

	entry->run_delay_ns = BPF_CORE_READ(task, sched_info.run_delay);
	entry->sleeps = BPF_CORE_READ(task, nvcsw);
}

/* Returns false if the ring buffer is full: user space has fallen behind. */
static __always_inline bool send_alert(struct trace_event_raw_sys_exit *ctx,
				       const struct syscall_entry *start,
				       __u64 now)
{
	struct bpf_pidns_info ids = {};
	struct syscall_entry end;
	struct alert *alert;
	long depth;

	/* Take space for one alert in the ring buffer. */
	alert = bpf_ringbuf_reserve(&alerts, sizeof(*alert), 0);
	if (!alert)
		return false;

	read_scheduler_counters(&end);
	bpf_get_ns_current_pid_tgid(namespace_dev, namespace_ino, &ids,
				    sizeof(ids));

	alert->time_ns = now;
	alert->duration_ns = now - start->start_ns;
	alert->runnable_ns = end.run_delay_ns - start->run_delay_ns;
	alert->sleeps = end.sleeps - start->sleeps;
	alert->ret = ctx->ret;
	alert->tid = ids.pid;
	alert->syscall = ctx->id;

	/* Where the program made the call; needs frame pointers to go deep. */
	depth = bpf_get_stack(ctx, alert->stack, sizeof(alert->stack),
			      BPF_F_USER_STACK);
	alert->stack_depth = depth > 0 ? depth / sizeof(__u64) : 0;

	/* Hand it to user space; this wakes the observer if it is waiting. */
	bpf_ringbuf_submit(alert, 0);
	return true;
}

SEC("tracepoint/raw_syscalls/sys_enter")
int on_sys_enter(void *ctx)
{
	struct syscall_entry entry = {};
	struct syscall_stats *cpu_stats;
	__u64 thread_id;

	if (!is_target())
		return 0;

	thread_id = bpf_get_current_pid_tgid();
	if (alert_threshold_ns)
		read_scheduler_counters(&entry);
	entry.start_ns = bpf_ktime_get_ns();
	if (bpf_map_update_elem(&syscall_start, &thread_id, &entry, BPF_ANY)) {
		cpu_stats = this_cpu_stats();
		if (cpu_stats)
			cpu_stats->start_failures++;
	}
	return 0;
}

SEC("tracepoint/raw_syscalls/sys_exit")
int on_sys_exit(struct trace_event_raw_sys_exit *ctx)
{
	struct syscall_stats *cpu_stats;
	struct syscall_entry *start;
	__u64 thread_id, now, duration_ns;

	if (!is_target())
		return 0;

	cpu_stats = this_cpu_stats();
	if (!cpu_stats)
		return 0;

	now = bpf_ktime_get_ns();
	thread_id = bpf_get_current_pid_tgid();
	start = bpf_map_lookup_elem(&syscall_start, &thread_id);
	if (!start) {
		/*
		 * The call was already running when the observer attached, or
		 * this is a new thread returning from a clone() it never entered.
		 */
		cpu_stats->unmatched_exits++;
		return 0;
	}

	duration_ns = now - start->start_ns;
	if (alert_threshold_ns && duration_ns > alert_threshold_ns) {
		if (!send_alert(ctx, start, now))
			cpu_stats->dropped_alerts++;
	}
	bpf_map_delete_elem(&syscall_start, &thread_id);

	cpu_stats->duration_hist[duration_bucket(duration_ns)]++;
	record_latency(ctx->id, duration_ns);
	if (ctx->ret < 0)
		cpu_stats->errors++;
	return 0;
}

/*
 * Message age: the producer stamps each message with CLOCK_MONOTONIC right
 * before sending it, and bpf_ktime_get_ns() reads the same clock. The consumer
 * receives with recv(), which is the recvfrom() system call.
 *
 * The syscalls/ tracepoints keep the arguments and the return value at the
 * same offsets as raw_syscalls/, so they use the same context structs.
 */
SEC("tracepoint/syscalls/sys_enter_recvfrom")
int on_recv_enter(struct trace_event_raw_sys_enter *ctx)
{
	__u64 thread_id, buffer;

	if (!message_size || !is_target())
		return 0;

	/* recv_all() asks for a whole message only when it starts a new one. */
	if (ctx->args[2] != message_size)
		return 0;

	thread_id = bpf_get_current_pid_tgid();
	buffer = ctx->args[1];
	bpf_map_update_elem(&recv_buffer, &thread_id, &buffer, BPF_ANY);
	return 0;
}

SEC("tracepoint/syscalls/sys_exit_recvfrom")
int on_recv_exit(struct trace_event_raw_sys_exit *ctx)
{
	struct syscall_stats *cpu_stats;
	struct __kernel_timespec sent;
	__u64 thread_id, now, buffer, sent_ns;
	__u64 *saved_buffer;

	if (!message_size || !is_target())
		return 0;

	now = bpf_ktime_get_ns();
	thread_id = bpf_get_current_pid_tgid();
	saved_buffer = bpf_map_lookup_elem(&recv_buffer, &thread_id);
	if (!saved_buffer)
		return 0; /* this call did not start a message */
	buffer = *saved_buffer;
	bpf_map_delete_elem(&recv_buffer, &thread_id);

	if (ctx->ret <= 0)
		return 0; /* end of stream or error: no message arrived */

	cpu_stats = this_cpu_stats();
	if (!cpu_stats)
		return 0;

	/* Only part of the message arrived; recv_all() reads the rest later. */
	if (ctx->ret != message_size)
		goto skip;

	if (bpf_probe_read_user(&sent, sizeof(sent),
				(void *)(buffer + timestamp_offset)))
		goto skip;

	sent_ns = sent.tv_sec * NSEC_PER_SEC + sent.tv_nsec;
	if (sent_ns > now)
		goto skip; /* not a CLOCK_MONOTONIC time: wrong layout */

	record_latency(MESSAGE_AGE_KEY, now - sent_ns);
	return 0;

skip:
	cpu_stats->skipped_messages++;
	return 0;
}

SEC("tracepoint/sched/sched_process_exit")
int on_thread_exit(void *ctx)
{
	__u64 thread_id;

	if (!is_target())
		return 0;

	/* exit() and exit_group() never reach sys_exit, so drop their entry. */
	thread_id = bpf_get_current_pid_tgid();
	bpf_map_delete_elem(&syscall_start, &thread_id);
	return 0;
}
