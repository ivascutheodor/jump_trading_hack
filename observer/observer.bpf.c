#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include "observer.h"

#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL

char LICENSE[] SEC("license") = "Dual BSD/GPL";

/* Target PID and the PID namespace it belongs to; set before load. */
const volatile __u32 target_tgid;
const volatile __u64 namespace_dev;
const volatile __u64 namespace_ino;

/* Syscall entry time per thread */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u64);   /* pid_tgid */
	__type(value, __u64); /* entry time, ns */
} syscall_start SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct syscall_stats);
} stats SEC(".maps");

/* Latency histogram per system call, created the first time it is made */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_HASH);
	__uint(max_entries, MAX_SYSCALLS);
	__uint(map_flags, BPF_F_NO_PREALLOC);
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

static __always_inline __u32 highest_bit(__u64 value)
{
	__u32 bit = 0;

	if (value >> 32) {
		value >>= 32;
		bit += 32;
	}
	if (value >> 16) {
		value >>= 16;
		bit += 16;
	}
	if (value >> 8) {
		value >>= 8;
		bit += 8;
	}
	if (value >> 4) {
		value >>= 4;
		bit += 4;
	}
	if (value >> 2) {
		value >>= 2;
		bit += 2;
	}
	if (value >> 1)
		bit += 1;
	return bit;
}

/* The highest bit picks the power of two, the next two bits its quarter. */
static __always_inline __u32 latency_bucket(__u64 duration_ns)
{
	__u32 shift, bucket;

	if (duration_ns < LATENCY_PARTS)
		return duration_ns;

	shift = highest_bit(duration_ns) - 2;
	bucket = shift * LATENCY_PARTS + (duration_ns >> shift);
	if (bucket >= LATENCY_BUCKETS)
		return LATENCY_BUCKETS - 1;
	return bucket;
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

SEC("tracepoint/raw_syscalls/sys_enter")
int on_sys_enter(void *ctx)
{
	struct syscall_stats *cpu_stats;
	__u64 thread_id, now;

	if (!is_target())
		return 0;

	thread_id = bpf_get_current_pid_tgid();
	now = bpf_ktime_get_ns();
	if (bpf_map_update_elem(&syscall_start, &thread_id, &now, BPF_ANY)) {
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
	__u64 thread_id, duration_ns;
	__u64 *start_time;

	if (!is_target())
		return 0;

	cpu_stats = this_cpu_stats();
	if (!cpu_stats)
		return 0;

	thread_id = bpf_get_current_pid_tgid();
	start_time = bpf_map_lookup_elem(&syscall_start, &thread_id);
	if (!start_time) {
		/*
		 * The call was already running when the observer attached, or
		 * this is a new thread returning from a clone() it never entered.
		 */
		cpu_stats->unmatched_exits++;
		return 0;
	}

	duration_ns = bpf_ktime_get_ns() - *start_time;
	bpf_map_delete_elem(&syscall_start, &thread_id);

	cpu_stats->duration_hist[duration_bucket(duration_ns)]++;
	record_latency(ctx->id, duration_ns);
	if (ctx->ret < 0)
		cpu_stats->errors++;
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
