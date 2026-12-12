/* Types shared by io.bpf.c and io.c. */
#ifndef IO_STATS_H
#define IO_STATS_H

#define MAX_RESOURCES 1024
#define RESOURCE_NAME_LENGTH 64

enum io_operation {
	IO_READ,
	IO_WRITE,
	IO_SYNC, /* fsync: wait until the data is on the disk */
	NUM_IO_OPERATIONS,
};

/*
 * Something a process has open. The number (fd) alone is not enough: after
 * close(), the next open() gets the same number for another file.
 */
struct resource_key {
	__u64 inode;
	__u32 device;
	__s32 fd;
};

/* Read once, at the first operation. */
struct resource_info {
	__u32 mode;   /* kind of file, as in stat() */
	__u16 family; /* sockets only: AF_UNIX, AF_INET, ... */
	__u16 local_port;
	__u16 remote_port;
	char name[RESOURCE_NAME_LENGTH]; /* without the directory */
};

struct io_counters {
	__u64 calls;
	__u64 errors;
	__u64 buffers; /* more than calls when readv or writev is used */
	__u64 bytes;
	__u64 time_ns;
};

struct resource_stats {
	struct io_counters operations[NUM_IO_OPERATIONS];
};

#endif /* IO_STATS_H */
