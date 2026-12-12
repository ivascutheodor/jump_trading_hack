#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include "observer.h"

#define NSEC_PER_USEC 1000ULL
#define NSEC_PER_MSEC 1000000ULL

char LICENSE[] SEC("license") = "Dual BSD/GPL";

/* Target PID and the PID namespace it belongs to; set before load. */
const volatile __u32 target_tgid;
const volatile __u64 pidns_dev;
const volatile __u64 pidns_ino;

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

/*
 * bpf_get_current_pid_tgid() returns global PIDs. They differ from the PIDs
 * user space sees inside a PID namespace (containers, WSL), so compare the
 * PID as seen from the observer's own namespace.
 */
static __always_inline bool is_target(void)
{
	struct bpf_pidns_info ns = {};

	if (bpf_get_ns_current_pid_tgid(pidns_dev, pidns_ino, &ns, sizeof(ns)))
		return false;

	return ns.tgid == target_tgid;
}

static __always_inline struct syscall_stats *this_cpu_stats(void)
{
	__u32 zero = 0;

	return bpf_map_lookup_elem(&stats, &zero);
}

static __always_inline __u32 duration_bucket(__u64 ns)
{
	/* Buckets: <10us, <100us, <1ms, <10ms, >=10ms. */
	if (ns < 10 * NSEC_PER_USEC)
		return 0;
	if (ns < 100 * NSEC_PER_USEC)
		return 1;
	if (ns < NSEC_PER_MSEC)
		return 2;
	if (ns < 10 * NSEC_PER_MSEC)
		return 3;
	return 4;
}

SEC("tracepoint/raw_syscalls/sys_enter")
int on_sys_enter(void *ctx)
{
	struct syscall_stats *s;
	__u64 pid_tgid, now;

	if (!is_target())
		return 0;

	pid_tgid = bpf_get_current_pid_tgid();
	now = bpf_ktime_get_ns();
	if (bpf_map_update_elem(&syscall_start, &pid_tgid, &now, BPF_ANY)) {
		s = this_cpu_stats();
		if (s)
			s->start_failures++;
	}
	return 0;
}

SEC("tracepoint/raw_syscalls/sys_exit")
int on_sys_exit(struct trace_event_raw_sys_exit *ctx)
{
	struct syscall_stats *s;
	__u64 pid_tgid, duration;
	__u64 *start;

	if (!is_target())
		return 0;

	s = this_cpu_stats();
	if (!s)
		return 0;

	pid_tgid = bpf_get_current_pid_tgid();
	start = bpf_map_lookup_elem(&syscall_start, &pid_tgid);
	if (!start) {
		/* The call was already running when the observer attached. */
		s->unmatched_exits++;
		return 0;
	}

	duration = bpf_ktime_get_ns() - *start;
	bpf_map_delete_elem(&syscall_start, &pid_tgid);

	s->duration_hist[duration_bucket(duration)]++;
	if (ctx->ret < 0)
		s->errors++;
	return 0;
}

SEC("tracepoint/sched/sched_process_exit")
int on_thread_exit(void *ctx)
{
	__u64 pid_tgid;

	if (!is_target())
		return 0;

	/* exit() and exit_group() never reach sys_exit, so drop their entry. */
	pid_tgid = bpf_get_current_pid_tgid();
	bpf_map_delete_elem(&syscall_start, &pid_tgid);
	return 0;
}
