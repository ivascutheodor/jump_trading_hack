/*
 * Follows the threads of one process through the scheduler: how long they run,
 * sleep, or wait for a CPU.
 *
 * These tracepoints run for every process on the machine, and `current` is
 * often not the thread they are about. Each hook therefore checks the task it
 * received as an argument before doing anything else.
 */
#include "vmlinux.h"
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "latency.bpf.h"
#include "scheduler_stats.h"

#define PF_EXITING 0x00000004

char LICENSE[] SEC("license") = "Dual BSD/GPL";

/* Target PID and the PID namespace it belongs to; set before load. */
const volatile __u32 target_tgid;
const volatile __u32 namespace_ino;

/*
 * State of each live thread. The key is the address of its task_struct: unlike
 * the thread id, it does not change when a thread calls exec().
 */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, MAX_THREADS);
	__type(key, __u64);
	__type(value, struct thread_times);
} threads SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct scheduler_stats);
} stats SEC(".maps");

/* How long threads waited for a CPU each time */
struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct syscall_latency);
} run_delay SEC(".maps");

/* Compare the PID as seen from the task's own PID namespace (WSL, containers). */
static __always_inline bool is_target(struct task_struct *task)
{
	struct pid *process = BPF_CORE_READ(task, signal, pids[PIDTYPE_TGID]);
	__u32 level = BPF_CORE_READ(process, level);

	if ((__u32)BPF_CORE_READ(process, numbers[level].nr) != target_tgid)
		return false;
	return BPF_CORE_READ(process, numbers[level].ns, ns.inum) ==
	       namespace_ino;
}

static __always_inline struct scheduler_stats *this_cpu_stats(void)
{
	__u32 key = 0;

	return bpf_map_lookup_elem(&stats, &key);
}

static __always_inline void record_run_delay(__u64 delay_ns)
{
	struct syscall_latency *latency;
	__u32 key = 0, bucket;

	latency = bpf_map_lookup_elem(&run_delay, &key);
	bucket = latency_bucket(delay_ns);
	if (latency && bucket < LATENCY_BUCKETS) /* the verifier needs this */
		latency->buckets[bucket]++;
}

static __always_inline struct thread_times *find_thread(struct task_struct *task)
{
	__u64 key = (__u64)task;

	return bpf_map_lookup_elem(&threads, &key);
}

/* First time we see this thread: what it did before is unknown. */
static __always_inline void start_thread(struct task_struct *task, __u32 state,
					 __u64 now)
{
	struct thread_times thread = {
		.since = now,
		.state = state,
		.last_cpu = UNKNOWN_CPU,
	};
	struct scheduler_stats *cpu_stats;
	__u64 key = (__u64)task;

	/* on_thread_exit() already removed it; don't add it back. */
	if (task->flags & PF_EXITING)
		return;

	if (state == THREAD_RUNNING)
		thread.last_cpu = bpf_get_smp_processor_id();

	if (bpf_map_update_elem(&threads, &key, &thread, BPF_NOEXIST)) {
		cpu_stats = this_cpu_stats();
		if (cpu_stats)
			cpu_stats->lost_threads++;
	}
}

/* Close the current state and start a new one. Returns the time it lasted. */
static __always_inline __u64 change_state(struct thread_times *thread,
					  __u32 new_state, __u64 now)
{
	__u32 old_state = thread->state;
	__u64 elapsed_ns = now - thread->since;

	if (old_state < NUM_THREAD_STATES) /* the verifier needs this bound */
		thread->time_ns[old_state] += elapsed_ns;
	thread->state = new_state;
	thread->since = now;
	return elapsed_ns;
}

/* `task` leaves the CPU: it fell asleep, or the kernel chose another thread. */
static __always_inline void switch_out(struct task_struct *task,
				       bool still_runnable, __u64 now)
{
	__u32 new_state = still_runnable ? THREAD_RUNNABLE : THREAD_BLOCKED;
	struct scheduler_stats *cpu_stats = this_cpu_stats();
	struct thread_times *thread = find_thread(task);

	if (!thread) {
		start_thread(task, new_state, now);
		return;
	}
	change_state(thread, new_state, now);

	if (!cpu_stats)
		return;
	if (still_runnable)
		cpu_stats->involuntary_switches++;
	else
		cpu_stats->voluntary_switches++;
}

/* `task` gets the CPU. */
static __always_inline void switch_in(struct task_struct *task, __u64 now)
{
	struct scheduler_stats *cpu_stats = this_cpu_stats();
	struct thread_times *thread = find_thread(task);
	__u32 cpu = bpf_get_smp_processor_id();
	bool was_runnable;
	__u64 elapsed_ns;

	if (!thread) {
		start_thread(task, THREAD_RUNNING, now);
		return;
	}
	was_runnable = thread->state == THREAD_RUNNABLE;
	elapsed_ns = change_state(thread, THREAD_RUNNING, now);
	if (was_runnable)
		record_run_delay(elapsed_ns);

	if (cpu_stats && thread->last_cpu != cpu &&
	    thread->last_cpu != UNKNOWN_CPU)
		cpu_stats->migrations++;
	thread->last_cpu = cpu;
}

static __always_inline void wake_up(struct task_struct *task)
{
	struct thread_times *thread;
	__u64 now;

	if (!is_target(task))
		return;

	now = bpf_ktime_get_ns();
	thread = find_thread(task);
	if (!thread)
		start_thread(task, THREAD_RUNNABLE, now);
	else if (thread->state == THREAD_BLOCKED)
		change_state(thread, THREAD_RUNNABLE, now);
	/* Otherwise it was woken before it really went to sleep. */
}

SEC("tp_btf/sched_switch")
int BPF_PROG(on_sched_switch, bool preempt, struct task_struct *prev,
	     struct task_struct *next, unsigned int prev_state)
{
	/* prev_state 0 is TASK_RUNNING: it did not ask to sleep. */
	bool still_runnable = preempt || prev_state == 0;

	if (is_target(prev))
		switch_out(prev, still_runnable, bpf_ktime_get_ns());
	if (is_target(next))
		switch_in(next, bpf_ktime_get_ns());
	return 0;
}

SEC("tp_btf/sched_wakeup")
int BPF_PROG(on_sched_wakeup, struct task_struct *task)
{
	wake_up(task);
	return 0;
}

/* First wakeup of a new thread */
SEC("tp_btf/sched_wakeup_new")
int BPF_PROG(on_sched_wakeup_new, struct task_struct *task)
{
	wake_up(task);
	return 0;
}

/* Keep the times of a thread that ends, then free its map entry. */
SEC("tp_btf/sched_process_exit")
int BPF_PROG(on_thread_exit, struct task_struct *task)
{
	struct scheduler_stats *cpu_stats = this_cpu_stats();
	struct thread_times *thread;
	__u64 key = (__u64)task;
	int state;

	if (!is_target(task))
		return 0;

	thread = find_thread(task);
	if (!thread || !cpu_stats)
		return 0;

	change_state(thread, THREAD_RUNNING, bpf_ktime_get_ns());
	for (state = 0; state < NUM_THREAD_STATES; state++)
		cpu_stats->time_ns[state] += thread->time_ns[state];
	bpf_map_delete_elem(&threads, &key);
	return 0;
}
