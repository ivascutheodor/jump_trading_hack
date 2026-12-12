/* Disk latency: how long the block devices take to serve each request. */
#ifndef BLKIO_H
#define BLKIO_H

struct blkio_reader;

/* Load and attach the block I/O programs. Returns 0 or a negative error. */
int blkio_start(struct blkio_reader **reader, int num_cpus);
void blkio_stop(struct blkio_reader *reader);

/* Read the map and compute the requests completed since the last sample. */
int blkio_sample(struct blkio_reader *reader);

/* Print the last sample as a JSON object, one field per operation. */
void blkio_print(const struct blkio_reader *reader);

#endif /* BLKIO_H */
