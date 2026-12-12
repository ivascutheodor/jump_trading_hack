# eBPF Market Data Observer: Report

## Summary

* A socket costs one system call per message on each side. Vectored I/O cuts this to one call for up to 64 messages.
* Shared memory needs no system call to move data. It needs them only when one side has to sleep and the other has to wake it.
* In `io-intensive`, every consumer calls `fsync` after each message. This takes most of the time and hides the differences between IPC mechanisms.

## How we measured

* `run.sh` ran each workload and IPC variant once per role, with the observer on the consumer, then on the producer. The raw data is in `results/`.
* Machine: Intel i7-13645HX laptop, WSL2 virtual machine with Ubuntu 24.04, kernel 6.18, 20 CPUs, ext4. This is not the course VM, so timings will differ there. Counts should change much less.
* The observed process starts paused and continues once the observer is attached. Otherwise `market-data` ends in about 5 ms, before the observer is ready.
* Each total therefore includes about 40 startup calls, such as loading libraries.

**Check against `strace -c`.** We ran eight variants again under `strace`. For the six that do not use shared memory, on both the consumer and the producer, the observer's total was exactly 3 higher than that of `strace`. The 3 extra calls most likely come from the small shell that starts the program paused. No start time was lost (`start_failures` is 0 in every file).

## Results

Total system calls for the whole run. "Calls per message" adds both sides together.

| Workload | IPC | Messages | Consumer | Producer | Calls per message |
| --- | --- | ---: | ---: | ---: | ---: |
| market-data | `shm` | 100 | 43 | 48 | 0.910 |
| market-data | `unix` | 100 | 142 | 152 | 2.940 |
| market-data | `net` | 100 | 142 | 151 | 2.930 |
| cpu-intensive | `shm` | 50,000 | 43 | 44 | 0.002 |
| cpu-intensive | `unix` | 10,000 | 51 | 57 | 0.011 |
| cpu-intensive | `net` | 10,000 | 10,042 | 10,046 | 2.009 |
| io-intensive | `shm` | 10,000 | 30,067 | 19,966 | 5.003 |
| io-intensive | `unix` | 10,000 | 30,110 | 10,140 | 4.025 |
| io-intensive | `net` | 10,000 | 30,112 | 10,139 | 4.025 |
| io-intensive | `iovec` | 10,000 | 20,270 | 296 | 2.057 |

`iovec` is TCP with `readv`/`writev`. The `cpu-intensive` `unix` variant also uses `readv`/`writev`, so it shows the effect of batching, not of UNIX sockets.

The `cpu-intensive` variants do not do the same work: `shm` computes 50,000 messages x 5,000 numbers and the socket variants 10,000 x 3,000. That is about 8 times more, so their run times cannot be compared directly.

Histogram of call durations for the consumers:

| Workload | IPC | <10us | <100us | <1ms | <10ms | >=10ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| cpu-intensive | `shm` | 39 | 3 | 0 | 1 | 0 |
| cpu-intensive | `unix` | 35 | 14 | 0 | 1 | 1 |
| cpu-intensive | `net` | 10,024 | 15 | 2 | 1 | 0 |
| io-intensive | `shm` | 15,777 | 4,287 | 9,201 | 802 | 0 |
| io-intensive | `unix` | 19,978 | 130 | 9,481 | 521 | 0 |
| io-intensive | `net` | 19,997 | 110 | 9,394 | 611 | 0 |
| io-intensive | `iovec` | 10,200 | 67 | 9,621 | 382 | 0 |

## Questions

### Which IPC mechanism makes the most system calls? Why?

It depends on whether the two sides have to wait for each other.

* **`market-data` and `cpu-intensive`: sockets,** unless they batch. Each message needs one `send` and one `recv`, because the data is copied through the kernel. TCP and UNIX sockets behave the same here: 142 calls each for the `market-data` consumer.
* **`io-intensive`: shared memory**, with 5.0 calls per message against 4.0 for sockets. The consumer is slow because of `fsync`, so the 100-message buffer stays full. The producer sleeps until a slot is free, and the consumer wakes it. Both actions are `futex` calls, about 3 per message in total.

Batching reduces calls the most. With `iovec`, the producer needs 296 calls instead of 10,139 for the same 10,000 messages.

### Why does the `shm` variant behave differently from the socket ones?

After `mmap`, reading and writing the buffer are plain memory accesses, so the kernel is not involved and the observer sees nothing. Two cases show what this means:

* **`cpu-intensive`:** the consumer makes 43 calls in over 70 seconds. It is not idle: it computes, and when the queue is empty it checks again in a loop. Few system calls do not mean little CPU use.
* **`io-intensive`:** the producer has 9,900 calls of 100us or more. The first 100 messages fit in the empty buffer, and each of the other 9,900 has to wait for the consumer.

With sockets, the kernel stores the data and does the waiting inside `send` and `recv`. The TCP producer finished all its calls in the first second, because the kernel buffers held every message. The UNIX producer had 48 calls of 10 ms or more, because its smaller buffer filled up and `send` had to wait.

### How does the histogram change between `cpu-intensive` and `io-intensive`?

* **`cpu-intensive`:** almost every call is in the first bucket: 99.8% under 10us for TCP. The time is spent computing, outside system calls.
* **`io-intensive`:** a second group appears between 100us and 10ms. It has 10,002 to 10,005 calls in all four variants. This matches the 10,001 `fsync` calls in the code: one per message and one at the end.

`fsync` waits for the disk, while `recv` and `write` usually only copy memory. This is why removing about 10,000 `recv` calls with `iovec` barely changed the run time, at 8 to 9 seconds for every variant.

## Design notes

* **PID namespaces.** Inside WSL or a container, the kernel's global PID is different from the one the user sees, and the original comparison never matched. The observer uses `bpf_get_ns_current_pid_tgid()` to compare the PID as seen from its own namespace.
* **Per-CPU counters.** Each CPU updates its own copy without locks, and `main.c` adds them up once per second.
* **Unmatched exits.** These are calls that were already running when the observer attached, or new threads returning from a `clone()` they never entered. We confirmed the second case with 2 and 8 threads.
* **Cleanup.** `exit()` never returns, so its start time is deleted when the thread ends. Otherwise the map would slowly fill up.
* **`run.sh` changes.** It starts the observed process paused, supports `iovec`, and stops the observer correctly when run without root.

## Limits

* Each combination ran once, so small timing differences are not meaningful.
* A call's duration includes time spent sleeping or waiting for a CPU. The observer cannot separate them yet.
* The observer reports only totals. We identified the calls (`futex`, `fsync`, `recv`) from the source code and `strace`.