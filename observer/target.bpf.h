/* Recognizes the observed process. Include after vmlinux.h. */
#ifndef TARGET_BPF_H
#define TARGET_BPF_H

#include <bpf/bpf_core_read.h>
#include <bpf/bpf_helpers.h>

/* Target PID and the PID namespace it belongs to; set before load. */
const volatile __u32 target_tgid;
const volatile __u32 namespace_ino;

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

#endif /* TARGET_BPF_H */
