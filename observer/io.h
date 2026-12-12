/* Reads and writes of the process, for each file, socket or pipe. */
#ifndef IO_H
#define IO_H

#include <sys/stat.h>
#include <sys/types.h>

struct io_reader;

/*
 * Load and attach the I/O programs for `pid`, seen from `pid_namespace`.
 * Returns 0 or a negative error code.
 */
int io_start(struct io_reader **reader, pid_t pid,
	     const struct stat *pid_namespace, int num_cpus);
void io_stop(struct io_reader *reader);

/* Read the maps and compute what changed since the previous sample. */
int io_sample(struct io_reader *reader);

/* Print the last sample as a JSON array, one object per resource used. */
void io_print(const struct io_reader *reader);

#endif /* IO_H */
