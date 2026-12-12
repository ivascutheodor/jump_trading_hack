/* Time spent running, blocked and waiting for a CPU, read from the kernel. */
#ifndef SCHEDULER_H
#define SCHEDULER_H

#include <sys/stat.h>
#include <sys/types.h>

struct scheduler_reader;

/*
 * Load and attach the scheduler programs for `pid`, seen from `pid_namespace`.
 * Returns 0 or a negative error code.
 */
int scheduler_start(struct scheduler_reader **reader, pid_t pid,
		    const struct stat *pid_namespace, int num_cpus);
void scheduler_stop(struct scheduler_reader *reader);

/* Read the maps and compute what changed since the previous sample. */
int scheduler_sample(struct scheduler_reader *reader);

/* Print the last sample as a JSON object. */
void scheduler_print(const struct scheduler_reader *reader);

#endif /* SCHEDULER_H */
