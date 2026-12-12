/*
 * Counts and times the page faults of one process, and reads how much memory
 * it has.
 *
 * Memory that is shared or mapped is used without system calls. The kernel is
 * only involved when a page is touched for the first time: a page fault.
 */
#include "vmlinux.h"
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "latency.bpf.h"
#include "memory_stats.h"
#include "target.bpf.h"

/* A fault that ended because the access was not allowed, or without memory */
#define FAULT_FAILED                                                  \
	(VM_FAULT_OOM | VM_FAULT_SIGBUS | VM_FAULT_SIGSEGV |          \
	 VM_FAULT_HWPOISON | VM_FAULT_HWPOISON_LARGE | VM_FAULT_FALLBACK)

char LICENSE[] SEC("license") = "Dual BSD/GPL";

const volatile __u32 num_cpus;

/* Where the data of each CPU starts, next to the per-CPU variables */
extern const void __per_cpu_offset __ksym;

/* The kernel changed how it counts pages in 6.2. These match both versions. */
struct mm_struct___percpu {
	struct percpu_counter rss_stat[NR_MM_COUNTERS];
} __attribute__((preserve_access_index));

struct mm_rss_stat___old {
	atomic_long_t count[NR_MM_COUNTERS];
} __attribute__((preserve_access_index));

struct mm_struct___old {
	struct mm_rss_stat___old rss_stat;
} __attribute__((preserve_access_index));

/*
 * The page fault a thread is in. When the kernel has to wait, for example for
 * the disk, it gives up and handles the same fault again. This counts as one.
 */
struct fault {
	__u64 start_ns; /* 0 if the thread is not in a fault */
	bool major;	/* one of the attempts read from the disk */
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct fault);
} current_fault SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct fault_stats);
} faults SEC(".maps");

/* The last values read; user space sees this variable directly. */
struct resident_pages resident;

SEC("fentry/handle_mm_fault")
int BPF_PROG(on_fault_start)
{
	struct task_struct *task = bpf_get_current_task_btf();
	struct fault *fault;

	if (!is_target(task))
		return 0;

	fault = bpf_task_storage_get(&current_fault, task, NULL,
				     BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (fault && fault->start_ns == 0)
		fault->start_ns = bpf_ktime_get_ns();
	return 0;
}

SEC("fexit/handle_mm_fault")
int BPF_PROG(on_fault_end, struct vm_area_struct *vma, unsigned long address,
	     unsigned int flags, struct pt_regs *regs, vm_fault_t result)
{
	struct task_struct *task = bpf_get_current_task_btf();
	struct fault_stats *cpu_faults;
	struct fault *fault, finished;
	__u32 key = 0, bucket;

	if (!is_target(task))
		return 0;

	fault = bpf_task_storage_get(&current_fault, task, NULL, 0);
	if (!fault || fault->start_ns == 0)
		return 0;
	if (result & VM_FAULT_MAJOR)
		fault->major = true;
	if (result & VM_FAULT_RETRY)
		return 0;

	finished = *fault;
	fault->start_ns = 0;
	fault->major = false;
	if (result & FAULT_FAILED)
		return 0;

	cpu_faults = bpf_map_lookup_elem(&faults, &key);
	bucket = latency_bucket(bpf_ktime_get_ns() - finished.start_ns);
	if (!cpu_faults || bucket >= LATENCY_BUCKETS)
		return 0;
	if (finished.major)
		cpu_faults->durations[FAULT_MAJOR].buckets[bucket]++;
	else
		cpu_faults->durations[FAULT_MINOR].buckets[bucket]++;
	return 0;
}

/* Each CPU keeps its recent changes to itself, so add them to the total. */
static __always_inline __s64 sum_counter(struct percpu_counter *counter)
{
	const void *per_cpu = BPF_CORE_READ(counter, counters);
	__s64 total = BPF_CORE_READ(counter, count);
	__u32 cpu;

	for (cpu = 0; cpu < num_cpus; cpu++) {
		unsigned long offset = 0;
		__s32 change = 0;

		bpf_probe_read_kernel(&offset, sizeof(offset),
				      &__per_cpu_offset + cpu * sizeof(offset));
		bpf_probe_read_kernel(&change, sizeof(change), per_cpu + offset);
		total += change;
	}
	return total;
}

static __always_inline __s64 count_pages(struct mm_struct *mm, int type)
{
	struct mm_struct___percpu *percpu_mm = (void *)mm;
	struct mm_struct___old *old_mm = (void *)mm;

	if (bpf_core_type_exists(struct mm_rss_stat___old))
		return BPF_CORE_READ(old_mm, rss_stat.count[type].counter);
	return sum_counter(__builtin_preserve_access_index(
		&percpu_mm->rss_stat[type]));
}

static __always_inline void read_resident_pages(struct task_struct *task)
{
	struct mm_struct *mm = BPF_CORE_READ(task, mm);

	if (!mm)
		return; /* the process is ending: keep the last values */
	resident.file = count_pages(mm, MM_FILEPAGES);
	resident.anonymous = count_pages(mm, MM_ANONPAGES);
	resident.shared = count_pages(mm, MM_SHMEMPAGES);
}

/* Runs for each thread on the machine when user space reads the iterator. */
SEC("iter/task")
int read_memory(struct bpf_iter__task *context)
{
	struct task_struct *task = context->task;

	if (task && task->pid == task->tgid && is_target(task))
		read_resident_pages(task);
	return 0;
}

/* The last chance to read the memory of a program that runs for a short time */
SEC("tracepoint/syscalls/sys_enter_exit_group")
int on_process_end(void *context)
{
	struct task_struct *task = (void *)bpf_get_current_task();

	if (is_target(task))
		read_resident_pages(task);
	return 0;
}
