# eBPF Market Data Observer: Report

## Summary

* A socket costs one system call per message on each side. Vectored I/O cuts this to one call for up to 64 messages.
* Shared memory needs no system call to move data. It needs them only when one side has to sleep and the other has to wake it.
* In `io-intensive`, every consumer calls `fsync` after each message. This takes most of the time and hides the differences between IPC mechanisms.
* A `market-data` message is 20 to 330us old when the consumer receives it. In `io-intensive` the slow consumer lets messages pile up: they wait up to about 0.2 s with UNIX sockets and up to about 6.5 s with TCP.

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
| cpu-intensive | `shm` | 50,000 | 43 | 43 | 0.002 |
| cpu-intensive | `unix` | 10,000 | 51 | 57 | 0.011 |
| cpu-intensive | `net` | 10,000 | 10,042 | 10,046 | 2.009 |
| io-intensive | `shm` | 10,000 | 30,072 | 19,965 | 5.004 |
| io-intensive | `unix` | 10,000 | 30,110 | 10,140 | 4.025 |
| io-intensive | `net` | 10,000 | 30,112 | 10,139 | 4.025 |
| io-intensive | `iovec` | 10,000 | 20,270 | 296 | 2.057 |

`iovec` is TCP with `readv`/`writev`. The `cpu-intensive` `unix` variant also uses `readv`/`writev`, so it shows the effect of batching, not of UNIX sockets.

The `cpu-intensive` variants do not do the same work: `shm` computes 50,000 messages x 5,000 numbers and the socket variants 10,000 x 3,000. That is about 8 times more, so their run times cannot be compared directly.

### Duration histograms

Number of calls in each duration bucket over the whole run, added up from the `syscall_duration_histogram` field in `results/`. The vertical axis is logarithmic: each line is 10 times more calls than the one below. A missing bar means no calls.

![Duration histograms for market-data](plots/histogram-market-data.png)

![Duration histograms for cpu-intensive](plots/histogram-cpu-intensive.png)

![Duration histograms for io-intensive](plots/histogram-io-intensive.png)

The exact numbers:

| Workload | IPC | Process | <10us | <100us | <1ms | <10ms | >=10ms |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| market-data | `shm` | consumer | 41 | 1 | 0 | 1 | 0 |
| market-data | `shm` | producer | 43 | 4 | 1 | 0 | 0 |
| market-data | `unix` | consumer | 139 | 1 | 2 | 0 | 0 |
| market-data | `unix` | producer | 145 | 4 | 2 | 0 | 1 |
| market-data | `net` | consumer | 136 | 4 | 2 | 0 | 0 |
| market-data | `net` | producer | 133 | 16 | 1 | 0 | 1 |
| cpu-intensive | `shm` | consumer | 39 | 3 | 0 | 1 | 0 |
| cpu-intensive | `shm` | producer | 39 | 3 | 1 | 0 | 0 |
| cpu-intensive | `unix` | consumer | 36 | 13 | 0 | 1 | 1 |
| cpu-intensive | `unix` | producer | 42 | 13 | 1 | 0 | 1 |
| cpu-intensive | `net` | consumer | 10,033 | 5 | 3 | 1 | 0 |
| cpu-intensive | `net` | producer | 10,038 | 6 | 1 | 0 | 1 |
| io-intensive | `shm` | consumer | 18,499 | 1,570 | 9,816 | 187 | 0 |
| io-intensive | `shm` | producer | 10,044 | 19 | 9,638 | 263 | 1 |
| io-intensive | `unix` | consumer | 19,990 | 117 | 9,806 | 197 | 0 |
| io-intensive | `unix` | producer | 10,052 | 38 | 2 | 0 | 48 |
| io-intensive | `net` | consumer | 20,011 | 97 | 9,617 | 387 | 0 |
| io-intensive | `net` | producer | 10,129 | 7 | 2 | 0 | 1 |
| io-intensive | `iovec` | consumer | 10,199 | 66 | 9,550 | 455 | 0 |
| io-intensive | `iovec` | producer | 290 | 4 | 1 | 0 | 1 |

### Duration of each system call

Main calls in `io-intensive`, in microseconds. The observer reports percentiles once per second, so p50, p90 and p99 here are the medians of those per-second values. The count and the maximum are for the whole run.

![p50 and p99 of the main calls in io-intensive](plots/percentiles-io-intensive.png)

| IPC | Process | Call | Count | p50 | p90 | p99 | Max |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| `shm` | consumer | `write` | 10,066 | 3.6 | 6.1 | 8.2 | 81.9 |
| `shm` | consumer | `fsync` | 10,001 | 655.4 | 786.4 | 1,310.7 | 8,388.6 |
| `shm` | consumer | `futex` | 9,961 | 10.2 | 10.2 | 20.5 | 229.4 |
| `shm` | producer | `futex` | 19,829 | 30.8 | 786.4 | 1,179.7 | 536,870.9 |
| `unix` | consumer | `recvfrom` | 10,001 | 2.0 | 3.1 | 5.1 | 41.0 |
| `unix` | consumer | `write` | 10,066 | 3.4 | 5.1 | 7.7 | 41.0 |
| `unix` | consumer | `fsync` | 10,001 | 786.4 | 786.4 | 1,310.7 | 7,340.0 |
| `net` | consumer | `recvfrom` | 10,003 | 1.3 | 2.6 | 2.9 | 458.8 |
| `net` | consumer | `write` | 10,066 | 3.1 | 5.6 | 10.2 | 57.3 |
| `net` | consumer | `fsync` | 10,001 | 786.4 | 917.5 | 1,572.9 | 10,485.8 |
| `iovec` | consumer | `readv` | 161 | 7.2 | 10.2 | 10.2 | 229.4 |
| `iovec` | consumer | `write` | 10,066 | 3.6 | 6.1 | 8.2 | 196.6 |
| `iovec` | consumer | `fsync` | 10,001 | 786.4 | 917.5 | 1,572.9 | 7,340.0 |

The longest `futex` call of the `shm` producer, about 0.5 s, is the wait at the start: `run.sh` starts the consumer half a second after the producer.

## Questions

### Which IPC mechanism makes the most system calls? Why?

It depends on whether the two sides have to wait for each other.

* **`market-data` and `cpu-intensive`: sockets,** unless they batch. Each message needs one `send` and one `recv`, because the data is copied through the kernel. TCP and UNIX sockets behave the same here: 142 calls each for the `market-data` consumer.
* **`io-intensive`: shared memory**, with 5.0 calls per message against 4.0 for sockets. The consumer is slow because of `fsync`, so the 100-message buffer stays full. The producer sleeps until a slot is free, and the consumer wakes it. Both actions are `futex` calls: 9,961 in the consumer and 19,829 in the producer, about 3 per message in total.

Batching reduces calls the most. With `iovec`, the producer needs 296 calls instead of 10,139 for the same 10,000 messages.

### Why does the `shm` variant behave differently from the socket ones?

After `mmap`, reading and writing the buffer are plain memory accesses, so the kernel is not involved and the observer sees nothing. Two cases show what this means:

* **`cpu-intensive`:** the consumer makes 43 calls in over 70 seconds. It is not idle: it computes, and when the queue is empty it checks again in a loop. Few system calls do not mean little CPU use.
* **`io-intensive`:** the producer has 9,902 calls of 100us or more. The first 100 messages fit in the empty buffer, and the other 9,900 each have to wait for the consumer, which explains almost all of them.

With sockets, the kernel stores the data and does the waiting inside `send` and `recv`. The TCP producer finished all its calls in the first second, because the kernel buffers held every message. The UNIX producer had 48 calls of 10 ms or more, because its smaller buffer filled up and `send` had to wait.

### How does the histogram change between `cpu-intensive` and `io-intensive`?

* **`cpu-intensive`:** almost every call is in the first bucket: 99.9% under 10us for TCP. The time is spent computing, outside system calls.
* **`io-intensive`:** a second group appears between 100us and 10ms. For the consumers it has 10,003 to 10,005 calls in all four variants. Almost all of them are the 10,001 `fsync` calls: one per message and one at the end.

`fsync` waits for the disk, while `recv` and `write` usually only copy memory. This is why removing about 10,000 `recv` calls with `iovec` barely changed the run time, at 8 to 9 seconds for every variant.

## Changes to `run.sh`

We did not modify any workload. We changed only the script that runs them, for three reasons:

| Problem | Change |
| --- | --- |
| `market-data` finishes in about 5 ms, before the observer has attached, so its calls are missed. | The observed process starts paused (`SIGSTOP`). The script waits until the observer is attached, then resumes it (`SIGCONT`). `exec` keeps the same PID. |
| The vectored variant, `io-intensive/net-sock-iovec`, could not be run from the script. | We added `iovec` as an IPC option for `io-intensive`. |
| A normal user cannot stop an observer started with `sudo`, so the script could hang at the end. | The script asks for the password at the start and stops the observer with `sudo`. |
| The observer must know where each message keeps its timestamp to measure its age. | For socket consumers, the script passes `unix` or `net` to the observer. |

## Bonus: latency percentiles per system call

**What it does.** Every second, the observer reports the p50, p90, p99 and maximum duration of each system call. p99 is the duration that 99% of the calls did not exceed. An average would hide the few slow calls, which matter most in trading.

**How it works.** Storing every duration would cost too much, so the kernel keeps a histogram for each system call. Every power of two is split into 4 buckets, so a bucket is at most 25% wide. To find p99, the observer adds up the buckets until it reaches 99% of the calls.

**Where the data is.** The kernel side uses the `syscall_latency` map: one row per system call number, 140 counters per row, and one copy per CPU. `observer/latency.c` adds up the CPUs, subtracts the previous second and prints a `syscalls` field at the end of each JSON line. The required fields are unchanged.

**Example.** One second of the `io-intensive` UNIX socket consumer, from a separate test run:

```json
"syscalls":[{"name":"write","count":1330,"p50_us":2.6,"p90_us":6.1,"p99_us":12.3,"max_us":41.0},{"name":"recvfrom","count":1321,"p50_us":1.5,"p90_us":3.6,"p99_us":8.2,"max_us":32.8},{"name":"fsync","count":1321,"p50_us":655.4,"p90_us":1048.6,"p99_us":1835.0,"max_us":10485.8}]
```

**What it shows.** `fsync` is the slow call. Its median is about 250 times that of `write`, and its slowest call took about 10 ms. Receiving a message usually takes about 2us or less, so a faster IPC mechanism would barely help this consumer. Across the whole test, both histograms counted the same 16,307 calls.

## Bonus: message age (tick to consumer)

**What it does.** For the socket variants, the observer measures how old each market data message is when the consumer receives it: from the moment the producer stamps it to the moment the consumer's `recv` returns. It reports this as `message_age`, with the same p50, p90, p99 and maximum as a system call. Messages whose age could not be measured are counted in `skipped_messages`.

**How it works.**

* The producers already write a `CLOCK_MONOTONIC` time into each message right before `send`. `bpf_ktime_get_ns()` reads the same clock, so no clock synchronization is needed and the workloads are unchanged.
* `recv` is the `recvfrom` system call. When it starts, the observer saves the address of the consumer's buffer, but only if the consumer asks for a whole message. `recv_all()` does that only when it starts a new message.
* When it returns a whole message, the observer reads the timestamp from that buffer with `bpf_probe_read_user()` and adds `now - timestamp` to a histogram. The ages share the `syscall_latency` map with the system calls, under key 511, which no system call uses.
* The observer must know where the timestamp is, so it takes the message layout as an argument: `observer PID unix` (32-byte message, timestamp at offset 0) or `observer PID net` (packed 27-byte message, timestamp at offset 11). `run.sh` passes it for socket consumers.

**Example.** From `results/market-data-net-consumer.json`, written by `run.sh`. `skipped_messages` is 0:

```json
{"name":"recvfrom","count":101,"p50_us":0.4,"p90_us":0.4,"p99_us":16.4,"max_us":65.5},
{"name":"message_age","count":100,"p50_us":49.2,"p90_us":57.3,"p99_us":57.3,"max_us":65.5}
```

**`market-data` results.** A run sends only 100 messages and takes a few milliseconds, so one run gives one sample, and the age changed a lot between runs. We therefore ran `run.sh` 10 more times for each socket variant and kept every output in `results/message-age/`. All 2,000 messages got an age and none were skipped.

![Message age in market-data over 10 runs per variant](plots/message-age-market-data.png)

Each dot is the p50 of one run, and its line goes up to the oldest message of that run. The exact values, in microseconds:

| Run | `unix` p50 | `unix` max | `net` p50 | `net` max |
| --- | ---: | ---: | ---: | ---: |
| `results/` | 131.1 | 163.8 | 49.2 | 65.5 |
| 1 | 131.1 | 131.1 | 57.3 | 114.7 |
| 2 | 57.3 | 65.5 | 196.6 | 327.7 |
| 3 | 49.2 | 81.9 | 81.9 | 163.8 |
| 4 | 131.1 | 131.1 | 98.3 | 114.7 |
| 5 | 41.0 | 49.2 | 81.9 | 81.9 |
| 6 | 98.3 | 114.7 | 20.5 | 41.0 |
| 7 | 163.8 | 163.8 | 20.5 | 41.0 |
| 8 | 49.2 | 57.3 | 24.6 | 57.3 |
| 9 | 229.4 | 229.4 | 49.2 | 262.1 |
| 10 | 114.7 | 131.1 | 49.2 | 57.3 |
| Median of runs 1-10 | 106.5 | 122.9 | 53.3 | 98.3 |

**`io-intensive` results.** 10,000 messages per run and 3 runs per variant, also kept in `results/message-age/` with the latency each consumer logged itself.

![Message age in io-intensive, second by second](plots/message-age-io-intensive.png)

The line is the observer's p50 for each second. The circles are the median of the latencies the consumer measured itself in the same second. The observer prints the top of its histogram bucket, so its line can sit up to 25% above the circles.

| IPC | Run | Aged | Skipped | Observer max | Consumer's own max |
| --- | ---: | ---: | ---: | ---: | ---: |
| `unix` | 1 | 10,000 | 0 | 234.9 ms | 219.3 ms |
| `unix` | 2 | 10,000 | 0 | 201.3 ms | 194.4 ms |
| `unix` | 3 | 10,000 | 0 | 201.3 ms | 196.0 ms |
| `net` | 1 | 9,998 | 2 | 7,516.2 ms | 6,517.8 ms |
| `net` | 2 | 9,998 | 2 | 7,516.2 ms | 6,480.6 ms |
| `net` | 3 | 9,998 | 2 | 6,442.5 ms | 6,414.0 ms |

**Check against the consumer's own clock.** The `io-intensive` consumers log a latency for every message, measured with `clock_gettime` right after `recv` returns. In all 6 runs, the largest value in that log falls in the same histogram bucket as the observer's maximum, and the chart shows that the medians of each second follow each other too. With UNIX sockets, the consumer's own p50 for a whole run was 108.7 to 114.5 ms, and the observer's per-second p50 was 117.4 ms in 18 of 21 seconds: the top of the bucket that holds those values. In each TCP run, 2 messages arrived in two pieces and were skipped, and those runs show 2 extra `recvfrom` calls.

**What it shows.**

* In `market-data`, `recv` takes about 1us or less (p90 of 0.4 to 1.3us in 19 of the 20 runs), but the message is already 20 to 330us old by then. It spends that time waiting in the socket, not in the call.
* With UNIX sockets, the oldest message of a run is at most 1.7 times as old as its p50, so all 100 messages wait about the same time. Between runs, the p50 of the same variant changed by more than 5 times (41 to 229us for UNIX). TCP had the lower median (53 against 107us), but the two ranges overlap, so more runs would be needed to rank them.
* In `io-intensive`, the consumer handles only 1,350 to 1,620 messages per second because of `fsync`, which is slower than the producer. With UNIX sockets the small socket buffer fills up and `send` blocks the producer (the 48 calls of 10 ms or more above), so the age stays flat at about 117 ms. At 1,500 messages per second, that is about 175 messages waiting in the socket.
* With TCP, the kernel buffers all 10,000 messages and the producer finishes in the first second. The age then grows by about 1 s every second, from 0.47 s to 6.4 s, in all 3 runs. A bigger buffer does not deliver prices sooner. It only lets them get older.

## Bonus: charts

`tools/plot_results.py` draws every chart in this report from the JSON files, so the charts always match the data: the three duration histograms, the system call percentiles and the two message age charts. It needs Python 3 and matplotlib, and `python3 tools/plot_results.py` redraws them after new runs.

## Bonus: cost of the observer

We timed a loop of `getppid()`, one of the cheapest system calls, so the added cost is easy to see. Each value is the median of 3 rounds. The loop made 3,000,000 calls per round, or 100,000 under `strace`.

| Setup | Time per call | Added cost |
| --- | ---: | ---: |
| No tracer | 76.5 ns | - |
| Observer watching another process | 154.2 ns | 77.7 ns |
| Observer, without percentiles | 256.6 ns | 180.1 ns |
| Observer, with percentiles | 262.4 ns | 185.9 ns |
| `strace -c` | 55,290.8 ns | 55,214.3 ns |

* The observer adds about 0.19us per call, and `strace` adds about 55us, roughly 300 times more. `strace` stops the process at every call, while eBPF runs inside the kernel without stopping it.
* The percentiles add about 6 ns, which is within the variation between rounds.
* The `io-intensive` consumer makes about 4,000 calls per second, so the observer costs it less than 0.1% of one CPU. A process making 1,000,000 calls per second would lose about 19%.

## Design notes

* **PID namespaces.** Inside WSL or a container, the kernel's global PID is different from the one the user sees, and the original comparison never matched. The observer uses `bpf_get_ns_current_pid_tgid()` to compare the PID as seen from its own namespace.
* **Per-CPU counters.** Each CPU updates its own copy without locks, and `main.c` adds them up once per second.
* **Unmatched exits.** These are calls that were already running when the observer attached, or new threads returning from a `clone()` they never entered. We confirmed the second case with 2 and 8 threads.
* **Cleanup.** `exit()` never returns, so its start time is deleted when the thread ends. Otherwise the map would slowly fill up.
* **Creating histogram rows.** A row of `syscall_latency` is created the first time its key is used, inside the BPF program, and that memory allocation can fail. In our first message age test, 48 of 100 ages were lost without being counted as skipped, which only a failed row creation explains. The observer now creates the `message_age` row before the consumer starts, and no age was lost in the 28 runs above.

## Limits

* Each combination ran once, so small timing differences are not meaningful.
* A call's duration includes time spent sleeping or waiting for a CPU. The observer cannot separate them yet.
* Percentiles are rounded up to the end of their bucket, so they can be up to 25% too high.
* The tracepoints run for every process on the machine, so processes we do not watch also pay a small cost per system call.
* Message age needs consumers that read whole messages with `recv`. It does not cover `shm`, `iovec` (which uses `readv`) or `cpu-intensive` (no timestamp). A message that arrives in two pieces is skipped.
* The per-system-call histograms can miss the first call of a system call, for the reason given under "Creating histogram rows". In `results/market-data-unix-consumer.json`, `recvfrom` shows 100 calls instead of 101. The missing one is most likely the first, slow call, since the maximum is only 1.8us.
