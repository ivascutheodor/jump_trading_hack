/*
 * Counts the calls, bytes and time of reads and writes, for each file, socket
 * or pipe that one process uses. Loaded only with --io.
 *
 * Each hook is on one system call, so other calls never run these programs.
 */
#include "vmlinux.h"
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_endian.h>
#include <bpf/bpf_helpers.h>
#include "io_stats.h"
#include "target.bpf.h"

#define S_IFMT 0170000
#define S_IFSOCK 0140000
#define AF_INET 2
#define AF_INET6 10

char LICENSE[] SEC("license") = "Dual BSD/GPL";

/* The call a thread is in, saved when it starts */
struct started_call {
	struct resource_key resource;
	__u64 start_ns;
	__u64 buffers;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct started_call);
} current_call SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, MAX_RESOURCES);
	__type(key, struct resource_key);
	__type(value, struct resource_info);
} resources SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_HASH);
	__uint(max_entries, MAX_RESOURCES);
	__type(key, struct resource_key);
	__type(value, struct resource_stats);
} io_stats SEC(".maps");

/* Calls that were not counted because the maps were full. */
__u64 lost_calls;

/* Follow the number in the process's table of open files. */
static __always_inline struct file *find_file(struct task_struct *task, __u32 fd)
{
	struct fdtable *table = BPF_CORE_READ(task, files, fdt);
	struct file **files = BPF_CORE_READ(table, fd);
	struct file *file = NULL;

	if (fd >= BPF_CORE_READ(table, max_fds))
		return NULL;
	bpf_probe_read_kernel(&file, sizeof(file), files + fd);
	return file;
}

static __always_inline void read_socket(struct file *file,
					struct resource_info *info)
{
	struct socket *socket = BPF_CORE_READ(file, private_data);
	struct sock *sock = BPF_CORE_READ(socket, sk);

	info->family = BPF_CORE_READ(sock, __sk_common.skc_family);
	if (info->family != AF_INET && info->family != AF_INET6)
		return;
	info->local_port = BPF_CORE_READ(sock, __sk_common.skc_num);
	info->remote_port =
		bpf_ntohs(BPF_CORE_READ(sock, __sk_common.skc_dport));
}

/* First operation on this resource: find out what it is. */
static __always_inline void add_resource(struct file *file,
					 const struct resource_key *key)
{
	struct resource_stats no_calls = {};
	struct resource_info info = {};
	const unsigned char *name;

	info.mode = BPF_CORE_READ(file, f_inode, i_mode);
	if ((info.mode & S_IFMT) == S_IFSOCK) {
		read_socket(file, &info);
	} else {
		name = BPF_CORE_READ(file, f_path.dentry, d_name.name);
		bpf_probe_read_kernel_str(info.name, sizeof(info.name), name);
	}
	/* Two threads may get here together; only the first one adds it. */
	bpf_map_update_elem(&io_stats, key, &no_calls, BPF_NOEXIST);
	bpf_map_update_elem(&resources, key, &info, BPF_NOEXIST);
}

static __always_inline int start_call(__u32 fd, __u64 buffers)
{
	struct task_struct *task = bpf_get_current_task_btf();
	struct started_call *call;
	struct file *file;
	struct inode *inode;

	if (!is_target(task))
		return 0;
	call = bpf_task_storage_get(&current_call, task, NULL,
				    BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!call)
		return 0;

	call->start_ns = 0;
	file = find_file(task, fd);
	if (!file)
		return 0; /* not open: the call will fail */

	inode = BPF_CORE_READ(file, f_inode);
	call->resource.inode = BPF_CORE_READ(inode, i_ino);
	call->resource.device = BPF_CORE_READ(inode, i_sb, s_dev);
	call->resource.fd = fd;
	if (!bpf_map_lookup_elem(&resources, &call->resource))
		add_resource(file, &call->resource);
	call->buffers = buffers;
	call->start_ns = bpf_ktime_get_ns();
	return 0;
}

static __always_inline int finish_call(enum io_operation operation, __s64 result)
{
	__u64 now = bpf_ktime_get_ns();
	struct task_struct *task = bpf_get_current_task_btf();
	struct resource_stats *stats;
	struct io_counters *counters;
	struct started_call *call;

	if (!is_target(task))
		return 0;
	call = bpf_task_storage_get(&current_call, task, NULL, 0);
	if (!call || call->start_ns == 0)
		return 0;

	stats = bpf_map_lookup_elem(&io_stats, &call->resource);
	if (!stats) {
		__sync_fetch_and_add(&lost_calls, 1);
		return 0;
	}
	counters = &stats->operations[operation];
	counters->calls++;
	counters->buffers += call->buffers;
	counters->time_ns += now - call->start_ns;
	if (result < 0)
		counters->errors++;
	else if (operation != IO_SYNC)
		counters->bytes += result;
	call->start_ns = 0;
	return 0;
}

/* The first argument of all these calls is the fd. */
#define COUNT_CALL(syscall, operation, buffers)                             \
	SEC("tracepoint/syscalls/sys_enter_" #syscall)                      \
	int enter_##syscall(struct trace_event_raw_sys_enter *context)      \
	{                                                                   \
		return start_call(context->args[0], buffers);               \
	}                                                                   \
	SEC("tracepoint/syscalls/sys_exit_" #syscall)                       \
	int exit_##syscall(struct trace_event_raw_sys_exit *context)        \
	{                                                                   \
		return finish_call(operation, context->ret);                \
	}

COUNT_CALL(read, IO_READ, 1)
COUNT_CALL(pread64, IO_READ, 1)
COUNT_CALL(readv, IO_READ, context->args[2])
COUNT_CALL(recvfrom, IO_READ, 1)
COUNT_CALL(write, IO_WRITE, 1)
COUNT_CALL(pwrite64, IO_WRITE, 1)
COUNT_CALL(writev, IO_WRITE, context->args[2])
COUNT_CALL(sendto, IO_WRITE, 1)
COUNT_CALL(fsync, IO_SYNC, 0)
