/* Page faults and resident memory of the process, read from the kernel. */
#ifndef MEMORY_H
#define MEMORY_H

#include <sys/stat.h>
#include <sys/types.h>

struct memory_reader;

/*
 * Load and attach the memory programs for `pid`, seen from `pid_namespace`.
 * Returns 0 or a negative error code.
 */
int memory_start(struct memory_reader **reader, pid_t pid,
		 const struct stat *pid_namespace, int num_cpus);
void memory_stop(struct memory_reader *reader);

/* Read the memory in use, and the page faults since the previous sample. */
int memory_sample(struct memory_reader *reader);

/* Print the last sample as a JSON object. */
void memory_print(const struct memory_reader *reader);

#endif /* MEMORY_H */
