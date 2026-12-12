/*
 * Disk latency: how long each request to a block device takes, from the
 * moment it is sent to the device until the device says it is done.
 * Loaded only with --blkio.
 *
 * Requests are often sent by kernel threads (writeback, the ext4 journal), not
 * by the process that wrote the data, so this covers every disk of the
 * machine, not one PID.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "blkio_stats.h"
#include "latency.bpf.h"

/* The operation is in the low bits of cmd_flags (REQ_OP_BITS is 8). */
#define REQ_OP_MASK ((1 << 8) - 1)

char LICENSE[] SEC("license") = "Dual BSD/GPL";

/* When each request still in flight was sent to the device */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 16384);
	__type(key, __u64);   /* address of its struct request */
	__type(value, __u64); /* time it was issued, ns */
} issued SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, struct blkio_stats);
} stats SEC(".maps");

/* Requests not measured because the map was full */
__u64 lost_requests;

static __always_inline __u32 operation(struct request *rq)
{
	switch (rq->cmd_flags & REQ_OP_MASK) {
	case REQ_OP_READ:
		return BLKIO_READ;
	case REQ_OP_WRITE:
		return BLKIO_WRITE;
	case REQ_OP_FLUSH:
		return BLKIO_FLUSH;
	default:
		return BLKIO_OTHER;
	}
}

/* The block layer hands the request to the disk driver. */
SEC("tp_btf/block_rq_issue")
int BPF_PROG(on_issue, struct request *rq)
{
	__u64 key = (__u64)rq;
	__u64 now = bpf_ktime_get_ns();

	if (bpf_map_update_elem(&issued, &key, &now, BPF_ANY))
		__sync_fetch_and_add(&lost_requests, 1);
	return 0;
}

/* The disk has finished the request. */
SEC("tp_btf/block_rq_complete")
int BPF_PROG(on_complete, struct request *rq, blk_status_t error,
	     unsigned int nr_bytes)
{
	struct blkio_stats *cpu_stats;
	__u64 key = (__u64)rq;
	__u64 *issue_ns, duration_ns;
	__u32 zero = 0, op, bucket;

	issue_ns = bpf_map_lookup_elem(&issued, &key);
	if (!issue_ns)
		return 0; /* issued before the observer attached */
	duration_ns = bpf_ktime_get_ns() - *issue_ns;
	bpf_map_delete_elem(&issued, &key);

	cpu_stats = bpf_map_lookup_elem(&stats, &zero);
	if (!cpu_stats)
		return 0;

	op = operation(rq);
	bucket = latency_bucket(duration_ns);
	if (op < NUM_BLKIO_OPERATIONS && bucket < LATENCY_BUCKETS) {
		/* the verifier needs both bounds */
		cpu_stats->latency[op].buckets[bucket]++;
		cpu_stats->bytes[op] += nr_bytes;
	}
	return 0;
}
