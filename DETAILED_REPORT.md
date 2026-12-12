# eBPF Market Data Observer: Detailed report

The main report is [REPORT.md](REPORT.md). This file has the same content in full detail: every measurement, check and limit.

## Summary

* **Headline change:** with our new `--wait=poll` option, the consumer spins instead of sleeping. A typical message arrives in 0.17us instead of 13us, about 75 times faster, but it uses a whole CPU core.
* A socket costs one system call per message on each side. Vectored I/O cuts this to one call for up to 64 messages.
* Shared memory needs no system call to move data. It needs them only when one side has to sleep and the other has to wake it.
* In `io-intensive`, every consumer calls `fsync` after each message. This takes most of the time and hides the differences between IPC mechanisms.
* These consumers run only 4 to 5% of the time. They are blocked for the rest, and almost never wait for a free CPU.
* Messages wait in the socket while the consumer is busy with `fsync`: about 0.1 s with UNIX sockets, and more than 6 s with TCP by the end of a run.

Besides the required metrics, we added:

| Addition | What it found |
| --- | --- |
| [Spin instead of sleep](#headline-change-wait-for-messages-by-spinning-instead-of-sleeping) | Typical message latency of 0.17us instead of 13us. |
| [Message age, from tick to consumer](#bonus-message-age-tick-to-consumer) | In `market-data`, half of the messages are already 20 to 229us old when they arrive, although `recv` itself takes about 1us. |
| [Latency percentiles per system call](#bonus-latency-percentiles-per-system-call) | `fsync` is the slow call: about 0.7 ms (p50), 250 times slower than `write`. |
| [Running, blocked or waiting for a CPU](#bonus-running-blocked-or-waiting-for-a-cpu) | `io-intensive` is limited by the disk, not by the CPU. We also found that the kernel's own counters hide most of the wait after a wake-up on an idle CPU. |
| [Page faults and memory in use](#bonus-page-faults-and-memory-in-use) | Shows data arriving through shared memory, where there are no system calls: 50,000 messages caused only 4 page faults. |
| [Reads and writes per file and socket](#bonus-reads-and-writes-per-file-socket-and-pipe) | `iovec` receives the same 270,000 bytes as `net` with 62 times fewer calls, but over 99% of the time goes into the `fsync` of one file. |
| [Disk latency (block I/O)](#bonus-disk-latency-block-io) | Each `fsync` costs 3 disk writes and 2 flushes. The 10 ms `fsync` outliers are slow flushes of the virtual disk. |
| [Start-up with and without cached files](#bonus-start-up-with-and-without-cached-files) | Reading the program from the disk adds about 2 ms before the first message. Preparing it in advance removes this. |
| [Latency alerts through a ring buffer](#bonus-latency-alerts-through-a-ring-buffer) | One line for each slow call, with the reason. On a busy machine, a `write` took 7.9 ms, and 6.6 ms of it was waiting for a CPU. |
| [Top N slowest calls](#top-n-slowest-calls-in-each-interval) | On an idle machine, the slowest calls of every second are all `fsync`. On a busy one, many of them also wait milliseconds for a CPU. |
| [Cost of the observer](#bonus-cost-of-the-observer) | About 0.2us per system call and 0.14us per context switch. For `io-intensive`, about 0.1% of one CPU. |
| [Comparison with strace, perf and bpftrace](#bonus-comparison-with-strace-perf-and-bpftrace) | The same counts as `strace`, about 250 times cheaper. `perf trace` costs 29 times more than we do and loses events. |
| [Live dashboard](#bonus-live-dashboard) | Draws the system calls, their latency, the message age and the thread states in a window while the programs run. |
| [Plotting script](#bonus-plotting-script) | Draws every chart in this report from `results/`. |
| [Changes to `run.sh`](#changes-to-runsh) | The observer now sees short programs from their first system call. |

## Project structure

```text
├── observer/               the observer
│   ├── main.c              loads everything, prints one JSON line per second
│   ├── observer.bpf.c      kernel side: counts and times every system call
│   ├── latency.*           percentiles (p50, p90, p99)
│   ├── scheduler.*         running, blocked or waiting for a CPU
│   ├── memory.*            page faults and memory in use
│   ├── io.*                reads and writes per file or socket   (--io)
│   ├── blkio.*             disk latency                          (--blkio)
│   └── alerts.*            slow calls, as they happen            (--alert-us, --top)
├── wait-modes/             our own workload: sleep or spin while waiting
├── dashboard/              live window
├── tools/                  plotting script, start-up test
├── run_all.sh              compiles everything, runs every workload and checks it
├── run.sh                  runs one workload with the observer
├── results/  plots/        our recorded data and charts
├── output/                 new runs go here, so results/ never changes
├── REPORT.md               the main report
├── DETAILED_REPORT.md      this file
├── README.md               the assignment, and how to run our solution
└── market-data/  cpu-intensive/  io-intensive/     given workloads, not modified
```

Files that end in `.bpf.c` run inside the kernel. The others are normal programs.

## Headline change: wait for messages by spinning instead of sleeping

A consumer with nothing to read has to wait. The usual way is to sleep until the producer wakes it. We added a second way, where it never leaves the CPU. A typical message then arrives in **0.17us instead of 13us, about 75 times faster**. The price is one whole CPU core.

### The two ways to wait

| | `--wait=futex` (default) | `--wait=poll` |
| --- | --- | --- |
| In short | Sleep until the doorbell rings | Stand at the door and keep looking |
| Waiting for a message | The consumer asks the kernel to put it to sleep (`futex` wait) | The consumer reads the message counter in a loop, with a CPU `pause` in between |
| When a message arrives | The producer makes a `futex` call, the kernel wakes the consumer, and the CPU switches to it | The consumer sees the new counter in its next check. The kernel is not involved |
| While nothing arrives | Uses almost no CPU | Uses 100% of one core |

Both are options of the same new programs, in `wait-modes/`. The original workloads are not modified, and the original `shm` results below are unchanged.

* **Same code around it.** One ring buffer in shared memory, with one producer and one consumer. Only `wait_for_change()` and `publish()` in `ring.c` look at the option.
* **No lock.** Each side changes only its own counter. The producer fills the slot first and then publishes the counter (release), and the consumer reads the counter first and then the slot (acquire), so it never sees a half-written message. The two counters are on different cache lines, so the two cores do not slow each other down.
* **No lost wake-up.** A `futex` waiter first announces that it will sleep, and the kernel checks the counter once more before it does. The producer makes the wake call only if somebody sleeps.
* **Fixed rate.** The producer sends at a fixed rate, like a market, instead of as fast as it can. Otherwise we would measure how long messages stand in a queue.

The consumer does the work of one of the original workloads for each message:

| `--work` | Messages | One message every | Work per message |
| --- | ---: | ---: | --- |
| `market-data` | 100,000 | 100us | Store the last price of the symbol |
| `cpu-intensive` | 5,000 | 2 ms | The Collatz calculation of `cpu-intensive/shm`, over 1 ms |

### Side by side

![Latency of both wait modes](plots/wait-modes.png)

Latency is the time from just before the producer publishes a message until the consumer sees it, measured with the same clock on both sides. Dots are the median of 5 runs (3 for the shared CPU), bars show the range over these runs. The axis is logarithmic. These runs were made without the observer.

| Latency | market-data, sleep | market-data, spin | cpu-intensive, sleep | cpu-intensive, spin |
| --- | ---: | ---: | ---: | ---: |
| p50 (typical) | 12.9us | **0.17us** | 47.7us | **0.19us** |
| p90 | 14.0us | **0.20us** | 146us | **0.28us** |
| p99 | 141us | **6.5us** | 175us | **8.6us** |
| p99.9 | 3,700us | **259us** | **342us** | 1,633us |

This is what the observer saw of the consumer, in one run of about 10 seconds per column:

| Observer | market-data, sleep | market-data, spin | cpu-intensive, sleep | cpu-intensive, spin |
| --- | ---: | ---: | ---: | ---: |
| System calls | 97,991 | 172 | 5,149 | 168 |
| of these, `futex` | 97,820 | 1 | 4,982 | 1 |
| Times it went to sleep (voluntary switches) | 97,799 | 1 | 4,983 | 1 |
| CPU used | 1.7% | 100% | 63% | 100% |
| Waiting for a free CPU, in total | 61 ms | 2 ms | 20 ms | 2 ms |

* **Sleeping costs one sleep and one wake-up for almost every message.** The producer pays too: each wake call takes it about 10us (p50). Spinning removes both.
* **The 13us are the wake-up itself.** The consumer waits only 0.5us (p50) in the scheduler's queue, so it is not competing for a CPU. Part of the cost seems to be waking an idle CPU: when another program keeps that CPU busy, the latency of sleeping drops to 2.7us.
* **A longer sleep makes waking slower.** In `cpu-intensive`, messages come 20 times less often, and the typical latency of sleeping grows from 13us to 48us. Spinning stays the same.
* **The total time is about 10 s everywhere**, because the producer sets the rate. Spinning makes each message arrive sooner, it does not process more of them.
* **System calls alone would mislead.** The spinning consumer makes almost none and looks idle. The scheduler part of the observer shows that it uses a full core.

### The trade-offs

* **It burns a whole core.** In `market-data` the consumer needs 1.7% of a CPU to do its job, and spinning uses 100%. This is deliberate: the core stays awake and keeps the program's data in its cache. It also means more power and heat, and less CPU for everything else.
* **It needs a core of its own.** We ran it again with a busy program on the same CPU (right panel). Sleeping still has a p50 of 2.7us, but spinning goes to 51us, with a p90 of 3.2 ms. The scheduler sees two programs that always want to run, so it takes the CPU away from the spinning one for milliseconds. `run.sh` therefore gives the two sides separate physical cores. Trading systems go further and isolate cores, so that the kernel puts nothing else there.
* **It does not fix the slowest messages here.** Up to p99 spinning is clearly better. At p99.9, `cpu-intensive` was even worse with spinning, and the runs vary a lot. Our guess is that this is the virtual machine: Windows can take a CPU away from WSL, and spinning cannot prevent that. We did not verify it.
* **It does not scale to many consumers.** Each spinning consumer needs its own core. Ten mostly idle consumers would need ten.
* **It only helps if the wait for the message matters.** In `io-intensive`, `fsync` takes about 800us per message, so saving 13us would change less than 2%. We did not build that variant.

When is it worth it? If every microsecond counts and cores are available, as in the critical path of a trading system, spin. For anything else, sleep. A common middle way is to spin for a few microseconds and then sleep, which keeps most of the speed when messages come often and frees the core when they do not. We did not build it.

### How to run it

```console
./run.sh market-data shm-futex       # or shm-poll; also with cpu-intensive
./wait-modes/compare.sh              # the repeated runs of the chart, without root
./dashboard/live.sh market-data-shm-futex market-data-shm-poll
```

`run.sh` passes the options `--wait` and `--work` to the programs. The consumer also writes its latencies to `output/<workload>-<ipc>-latency.json`. With the observer attached, the typical latencies were almost the same (13.3us and 0.18us in `market-data`).

## How we measured

* `run.sh` ran each workload and IPC variant once per role, with the observer on the consumer, then on the producer. The raw data is in `results/`. The scripts now write to `output/` instead, so that new runs do not replace the submitted data.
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
| io-intensive | `shm` | 10,000 | 30,057 | 19,964 | 5.002 |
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
| market-data | `shm` | consumer | 40 | 2 | 0 | 1 | 0 |
| market-data | `shm` | producer | 46 | 1 | 1 | 0 | 0 |
| market-data | `unix` | consumer | 139 | 2 | 0 | 1 | 0 |
| market-data | `unix` | producer | 140 | 10 | 1 | 0 | 1 |
| market-data | `net` | consumer | 131 | 7 | 3 | 1 | 0 |
| market-data | `net` | producer | 139 | 8 | 3 | 0 | 1 |
| cpu-intensive | `shm` | consumer | 39 | 3 | 0 | 1 | 0 |
| cpu-intensive | `shm` | producer | 39 | 3 | 1 | 0 | 0 |
| cpu-intensive | `unix` | consumer | 37 | 12 | 0 | 1 | 1 |
| cpu-intensive | `unix` | producer | 43 | 12 | 1 | 0 | 1 |
| cpu-intensive | `net` | consumer | 10,009 | 28 | 4 | 1 | 0 |
| cpu-intensive | `net` | producer | 10,029 | 15 | 1 | 0 | 1 |
| io-intensive | `shm` | consumer | 16,756 | 3,298 | 9,554 | 447 | 2 |
| io-intensive | `shm` | producer | 10,036 | 27 | 9,367 | 532 | 2 |
| io-intensive | `unix` | consumer | 19,935 | 172 | 9,660 | 339 | 4 |
| io-intensive | `unix` | producer | 10,062 | 26 | 4 | 0 | 48 |
| io-intensive | `net` | consumer | 20,020 | 88 | 9,583 | 421 | 0 |
| io-intensive | `net` | producer | 10,122 | 14 | 2 | 0 | 1 |
| io-intensive | `iovec` | consumer | 10,149 | 117 | 9,679 | 324 | 1 |
| io-intensive | `iovec` | producer | 274 | 20 | 1 | 0 | 1 |

### Duration of each system call

Main calls in `io-intensive`, in microseconds. The observer reports percentiles once per second, so p50, p90 and p99 here are the medians of those per-second values. The count and the maximum are for the whole run.

![p50 and p99 of the main calls in io-intensive](plots/percentiles-io-intensive.png)

| IPC | Process | Call | Count | p50 | p90 | p99 | Max |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| `shm` | consumer | `write` | 10,066 | 3.6 | 6.7 | 12.3 | 49.2 |
| `shm` | consumer | `fsync` | 10,001 | 786.4 | 917.5 | 1,704.0 | 10,485.8 |
| `shm` | consumer | `futex` | 9,946 | 10.2 | 13.3 | 28.7 | 98.3 |
| `shm` | producer | `futex` | 19,828 | 20.5 | 786.4 | 1,572.9 | 536,870.9 |
| `unix` | consumer | `recvfrom` | 10,001 | 2.0 | 3.6 | 6.7 | 196.6 |
| `unix` | consumer | `write` | 10,066 | 3.1 | 5.6 | 9.2 | 41.0 |
| `unix` | consumer | `fsync` | 10,001 | 655.4 | 786.4 | 2,621.4 | 12,582.9 |
| `net` | consumer | `recvfrom` | 10,003 | 1.6 | 3.1 | 3.6 | 196.6 |
| `net` | consumer | `write` | 10,066 | 3.6 | 6.1 | 10.2 | 57.3 |
| `net` | consumer | `fsync` | 10,001 | 786.4 | 917.5 | 1,704.0 | 7,340.0 |
| `iovec` | consumer | `readv` | 161 | 7.2 | 10.2 | 16.4 | 65.5 |
| `iovec` | consumer | `write` | 10,066 | 3.1 | 6.1 | 10.2 | 57.3 |
| `iovec` | consumer | `fsync` | 10,001 | 655.4 | 852.0 | 1,572.9 | 14,680.1 |

The longest `futex` call of the `shm` producer, about 0.5 s, is the wait at the start: `run.sh` starts the consumer half a second after the producer.

## Questions

### Which IPC mechanism makes the most system calls? Why?

It depends on whether the two sides have to wait for each other.

* **`market-data` and `cpu-intensive`: sockets,** unless they batch. Each message needs one `send` and one `recv`, because the data is copied through the kernel. TCP and UNIX sockets behave the same here: 142 calls each for the `market-data` consumer.
* **`io-intensive`: shared memory**, with 5.0 calls per message against 4.0 for sockets. The consumer is slow because of `fsync`, so the 100-message buffer stays full. The producer sleeps until a slot is free, and the consumer wakes it. Both actions are `futex` calls: 9,946 in the consumer and 19,828 in the producer, about 3 per message in total.

Batching reduces calls the most. With `iovec`, the producer needs 296 calls instead of 10,139 for the same 10,000 messages.

### Why does the `shm` variant behave differently from the socket ones?

After `mmap`, reading and writing the buffer are plain memory accesses, so the kernel is not involved and the observer sees nothing. Two cases show what this means:

* **`cpu-intensive`:** the consumer makes 43 calls in over 70 seconds. It is not idle: it uses 100% of a CPU. It computes, and when the queue is empty it checks again in a loop. Few system calls do not mean little CPU use.
* **`io-intensive`:** the producer has 9,901 calls of 100us or more. The first 100 messages fit in the empty buffer, and the other 9,900 each have to wait for the consumer, which explains almost all of them.

With sockets, the kernel stores the data and does the waiting inside `send` and `recv`. The TCP producer finished all its calls in the first second, because the kernel buffers held every message. The UNIX producer had 48 calls of 10 ms or more, because its smaller buffer filled up and `send` had to wait.

### How does the histogram change between `cpu-intensive` and `io-intensive`?

* **`cpu-intensive`:** almost every call is in the first bucket: 99.7% under 10us for the TCP consumer. The time is spent computing, outside system calls.
* **`io-intensive`:** a second group appears, almost all of it between 100us and 10ms. For the consumers, 10,003 or 10,004 calls take 100us or more in all four variants. Almost all of them are the 10,001 `fsync` calls: one per message and one at the end.

`fsync` waits for the disk, while `recv` and `write` usually only copy memory. This is why removing about 10,000 `recv` calls with `iovec` barely changed the run time, between 7.0 and 7.6 seconds for every variant.

## Changes to `run.sh`

We did not modify any workload. We changed only the script that runs them, for these reasons:

| Problem | Change |
| --- | --- |
| `market-data` finishes in about 5 ms, before the observer has attached, so its calls are missed. | The observed process starts paused (`SIGSTOP`). The script waits until the observer is attached, then resumes it (`SIGCONT`). `exec` keeps the same PID. |
| The vectored variant, `io-intensive/net-sock-iovec`, could not be run from the script. | We added `iovec` as an IPC option for `io-intensive`. |
| A normal user cannot stop an observer started with `sudo`, so the script could hang at the end. | The script asks for the password at the start and stops the observer with `sudo`. |
| The new `--wait=futex` and `--wait=poll` programs need to be run too. | We added the IPC options `shm-futex` and `shm-poll`. They run on fixed CPUs if the machine has at least 8. |
| The options of the observer, such as `--io`, could not be used from the script. | It passes on the options in the variable `OBSERVER_OPTIONS`. |
| To measure the age of a message, the observer must know where its timestamp is. | For the socket consumers of `market-data` and `io-intensive`, the script passes `unix` or `net` to the observer. |

## Bonus: latency percentiles per system call

**What it does.** Every second, the observer reports the p50, p90, p99 and maximum duration of each system call. p99 is the duration that 99% of the calls did not exceed. An average would hide the few slow calls, which matter most in trading.

**How it works.** Storing every duration would cost too much, so the kernel keeps a histogram for each system call. Every power of two is split into 4 buckets, so a bucket is at most 25% wide. To find p99, the observer adds up the buckets until it reaches 99% of the calls.

**Where the data is.** The kernel side uses the `syscall_latency` map: one row per system call number, 140 counters per row, and one copy per CPU. `observer/latency.c` adds up the CPUs, subtracts the previous second and prints a `syscalls` field at the end of each JSON line. The required fields are unchanged.

**Example.** One second of the `io-intensive` UNIX socket consumer, from a separate test run:

```json
"syscalls":[{"name":"write","count":1330,"p50_us":2.6,"p90_us":6.1,"p99_us":12.3,"max_us":41.0},{"name":"recvfrom","count":1321,"p50_us":1.5,"p90_us":3.6,"p99_us":8.2,"max_us":32.8},{"name":"fsync","count":1321,"p50_us":655.4,"p90_us":1048.6,"p99_us":1835.0,"max_us":10485.8}]
```

**What it shows.** `fsync` is the slow call. Its median is about 250 times that of `write`, and its slowest call took about 10 ms. Receiving a message usually takes about 2us or less, so a faster IPC mechanism would barely help this consumer. Across the whole test, both histograms counted the same 16,307 calls.

## Bonus: running, blocked or waiting for a CPU

**What it does.** A slow system call does not say why it was slow. The `scheduler` field splits the time of the observed threads into three states:

* **Running:** the thread is on a CPU.
* **Blocked:** the thread sleeps until something happens, such as a disk write or a new message.
* **Runnable:** the thread is ready, but has to wait for a free CPU. The program loses this time even when its code is perfect.

It also reports the CPU usage, the context switches, the moves between CPUs (`migrations`), and the p50, p90, p99 and maximum of each wait for a CPU (`run_delay`). A switch is *voluntary* when the thread went to sleep by itself, and *involuntary* when the kernel took the CPU away.

**How it works.** `observer/scheduler.bpf.c` uses three scheduler tracepoints:

| Event | Tracepoint | Change |
| --- | --- | --- |
| The thread leaves the CPU | `sched_switch`, as `prev` | running to blocked, or to runnable if it did not ask to sleep |
| Something wakes it up | `sched_wakeup`, `sched_wakeup_new` | blocked to runnable |
| It gets a CPU | `sched_switch`, as `next` | runnable to running |

Each change adds the elapsed time to the old state. Once per second, `observer/scheduler.c` also adds the state that is still open. Otherwise a thread that computes without a break would show 0% CPU.

**Example.** One second of `results/io-intensive-unix-consumer.json`:

```json
"scheduler":{"cpu_percent":3.8,"running_us":37738,"blocked_us":960058,"runnable_us":2955,"voluntary_switches":2975,"involuntary_switches":0,"migrations":1,"lost_threads":0,"run_delay":{"count":2975,"p50_us":0.8,"p90_us":1.8,"p99_us":4.1,"max_us":28.7}}
```

**Results.** The whole run, for each result file:

![Share of time running, blocked and waiting for a CPU](plots/thread-states.png)

The producers start 0.5 s before the consumers, so most of them show about 0.5 s blocked while they wait for the connection. The numbers for the two longer workloads:

| Workload | IPC | Process | Running | Blocked | Runnable | Voluntary | Involuntary | Migrations | Wait p50 (us) | Wait max (us) |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| cpu-intensive | `shm` | consumer | 100.0% | 0.0% | 0.00% | 1 | 131 | 12 | 8.2 | 786.4 |
| cpu-intensive | `shm` | producer | 100.0% | 0.0% | 0.00% | 0 | 143 | 12 | 8.2 | 163.8 |
| cpu-intensive | `unix` | consumer | 51.9% | 48.1% | 0.01% | 2 | 31 | 0 | 10.2 | 917.5 |
| cpu-intensive | `unix` | producer | 93.8% | 6.2% | 0.00% | 1 | 16 | 3 | 9.2 | 41.0 |
| cpu-intensive | `net` | consumer | 99.9% | 0.0% | 0.03% | 2 | 39 | 1 | 10.2 | 2,621.4 |
| cpu-intensive | `net` | producer | 93.6% | 6.4% | 0.01% | 1 | 31 | 4 | 8.2 | 196.6 |
| io-intensive | `shm` | consumer | 5.1% | 94.7% | 0.26% | 20,122 | 0 | 4 | 0.8 | 41.0 |
| io-intensive | `shm` | producer | 0.7% | 99.1% | 0.13% | 9,927 | 0 | 2 | 0.8 | 49.2 |
| io-intensive | `unix` | consumer | 3.9% | 95.7% | 0.31% | 20,120 | 0 | 2 | 0.8 | 41.0 |
| io-intensive | `unix` | producer | 0.2% | 99.8% | 0.00% | 48 | 0 | 0 | 4.6 | 12.3 |
| io-intensive | `net` | consumer | 4.0% | 95.8% | 0.29% | 20,123 | 0 | 3 | 0.9 | 41.0 |
| io-intensive | `net` | producer | 2.5% | 97.5% | 0.01% | 1 | 1 | 0 | 20.5 | 20.5 |
| io-intensive | `iovec` | consumer | 3.7% | 96.0% | 0.26% | 20,111 | 0 | 1 | 0.8 | 24.6 |
| io-intensive | `iovec` | producer | 0.9% | 99.1% | 0.00% | 1 | 0 | 0 | 10.2 | 10.2 |

"Wait" is one wait for a CPU. As for the system calls, its p50 is the median of the values of each second.

**What it shows.**

* **`io-intensive` is limited by the disk, not by the CPU.** The consumers run 4 to 5% of the time and wait for a CPU only about 0.3% of it. More or faster CPUs would not help.
* **Each `fsync` sleeps twice.** The consumers have about 20,120 voluntary switches for 10,001 `fsync` calls.
* **The slow `send` calls are sleeps.** The UNIX producer has 48 calls of 10 ms or more, and exactly 48 voluntary switches.
* **Few system calls can hide a busy process.** In `cpu-intensive`, the `shm` consumer makes 43 calls but uses 100% of a CPU. The kernel interrupted it 131 times, and it got a CPU back within 0.8 ms each time.
* **Batching can cost time.** In `cpu-intensive`, the UNIX producer computes all 10,000 numbers before it sends anything, so the consumer sleeps for 7.9 s. With TCP, each number is sent right away and both sides compute at the same time. UNIX makes 51 calls instead of 10,042, but takes 16.3 s instead of 9.0 s.

![CPU usage in each second of cpu-intensive](plots/cpu-usage-cpu-intensive.png)

The script observes one process at a time, so the two lines in each chart come from two separate runs.

**Check against the kernel.** We ran four small test programs and compared the observer with the kernel's own counters (`getrusage` and `/proc/self/schedstat`, used only for this check). The number of switches matched exactly in all four. For a program that computes, two programs sharing one CPU, and a program with 4 threads, the CPU time matched within 1%.

The fourth program woke up from a short sleep 2,483 times, and its times did not match:

| | Kernel | Observer | Our hooks, with the kernel's clock |
| --- | ---: | ---: | ---: |
| CPU time | 79.3 ms | 48.1 ms | 79.9 ms |
| Waiting for a CPU | 5.7 ms | 31.5 ms | 5.7 ms |

The cause is how the kernel keeps time. When it wakes a thread on an idle CPU, it reads its clock at the wakeup and, to save work, [reuses that value](https://github.com/torvalds/linux/blob/v6.18/kernel/sched/core.c#L2212-L2217) when the thread starts to run. The time in between is then counted as CPU time instead of waiting. In our test the clock had not moved in 2,316 of 2,484 wakeups. When our hooks read the kernel's clock instead of the real time, they gave the kernel's numbers. The observer reads the real time, so it shows this wait, about 10us per wakeup here. The kernel's counters hide most of it.

## Bonus: page faults and memory in use

**What it does.** Shared memory moves data without system calls, so a system call observer is blind to it. The kernel still notices one thing: the first time a program touches a page of memory (4 KB), the page is not connected to the program yet. The CPU stops the program, the kernel connects the page, and the program continues. This is a page fault. The new `memory` field reports:

* **Minor faults:** the data was already in memory, or the page only had to be filled with zeros.
* **Major faults:** the data had to be read from the disk first.
* **The memory in use** (resident set size, `rss_kb`), split into three kinds: `file_kb` (program code and libraries), `anonymous_kb` (heap and stack) and `shared_kb` (shared memory).

For both kinds of faults it gives the count and the p50, p90, p99 and maximum duration, with the same histogram as for the system calls.

**How it works.** The kernel side is `observer/memory.bpf.c`:

| Hook | When it runs | What it does |
| --- | --- | --- |
| `fentry/handle_mm_fault` | The kernel starts to handle a fault | Saves the time for this thread |
| `fexit/handle_mm_fault` | The kernel is done | Adds the duration to the minor or the major histogram |
| `iter/task` | Once per second, when `observer/memory.c` asks | Reads the memory counters of the process |
| `sys_enter_exit_group` | The process is about to end | Reads the counters one last time, for programs that run only a few milliseconds |

* **A fault that waits counts once.** When the kernel has to wait for the disk, it gives up and handles the same fault again. The program keeps the first start time, so the duration includes the wait.
* **Why not `exceptions:page_fault_user`?** That tracepoint runs only at the start of a fault. It does not tell how long the fault takes, or if it needed the disk.
* **The counters are spread over the CPUs.** Each CPU keeps its last few changes to itself. Our program adds them up, so the memory is exact to the page. `/proc` is not used.
* **It is optional.** These hooks need a newer kernel than the rest of the observer. If they cannot be loaded, the observer says so and continues without the `memory` field.

**Example.** The first second of `results/memory/market-data-shm-poll-consumer.json`:

```json
"memory":{"rss_kb":2292,"file_kb":1380,"anonymous_kb":884,"shared_kb":28,"minor_faults":{"count":338,"p50_us":1.0,"p90_us":2.6,"p99_us":6.1,"max_us":20.5},"major_faults":{"count":0}}
```

### Check against the kernel

We wrote a small program that touches 20,000 new pages, 5,000 shared pages and 4,000 pages of a file that is not in memory. Then it prints the kernel's own counters (`getrusage` and `/proc/self/status`, used only for this check). The output is in `results/memory/check.txt`.

| | Kernel | Observer |
| --- | ---: | ---: |
| Minor faults | 25,000 | 25,002 |
| Major faults | 4,000 | 4,000 |
| Anonymous memory | 80,104 KB | 80,104 KB |
| Shared memory | 20,000 KB | 20,000 KB |
| File memory | 17,576 KB | 17,640 KB |

The program printed its counters before it ended, and the observer watched it until the end. That most likely explains the 2 extra faults and the extra 64 KB of program code. A typical major fault took 24.6us and a typical minor one 0.5us, so going to the disk costs about 50 times more.

### What it shows

We recorded every consumer again with `run.sh`. The files are in `results/memory/`, because the older ones in `results/` do not have the new field.

| Consumer | System calls | Faults in the first second | Faults after that, before the last second | Most memory | Shared memory |
| --- | ---: | ---: | ---: | ---: | ---: |
| market-data `shm` | 43 | 60 | - | 1,608 KB | - |
| market-data `unix` | 142 | 59 | - | 1,608 KB | 0 KB |
| market-data `net` | 142 | 60 | - | 1,672 KB | 0 KB |
| market-data `shm-futex` | 97,568 | 335 | 0 | 2,292 KB | 28 KB |
| market-data `shm-poll` | 172 | 338 | 0 | 2,292 KB | 28 KB |
| cpu-intensive `shm` | 43 | 53 | 3 | 1,604 KB | 196 KB |
| cpu-intensive `unix` | 51 | 100 | 0 | 1,796 KB | 0 KB |
| cpu-intensive `net` | 10,042 | 51 | 0 | 1,672 KB | 0 KB |
| io-intensive `shm` | 30,132 | 63 | 0 | 1,624 KB | 4 KB |
| io-intensive `unix` | 30,110 | 61 | 0 | 1,620 KB | 0 KB |
| io-intensive `net` | 30,112 | 62 | 0 | 1,684 KB | 0 KB |
| io-intensive `iovec` | 20,270 | 62 | 0 | 1,688 KB | 0 KB |

There were no major faults: the programs and libraries were already in memory. The original `market-data` runs last only a few milliseconds. The `shm` one gives its shared memory back before it ends, so the observer cannot see it.

**We can now see data arrive through shared memory.** In `cpu-intensive`, the `shm` consumer makes no system calls between its start and its end, more than a minute later. Its memory shows the progress:

![Shared memory of the cpu-intensive shm consumer](plots/shared-memory-cpu-intensive.png)

The queue is one array of 50,000 numbers, about 196 KB. The consumer moves through it, and each time it reaches a part it has not touched yet, there is a page fault. The kernel connects up to 16 pages (64 KB) at once, so 4 faults are enough for all 50,000 messages.

**But faults do not count messages.** In `io-intensive`, the ring of 100 messages fits in one page (4 KB). After the first touch, 10,000 messages go through that page without another fault. Shared memory is cheap for the same reason: the cost is paid once per page, not once per message.

**A fast program should pay this cost before it starts.** A fault stops the program, usually for 1us but up to 57us in these runs, while a message in `--wait=poll` arrives in 0.17us. Our `wait-modes` programs therefore touch all their memory before the first message (`MAP_POPULATE` for the ring, a loop for the array of latencies). It costs about 340 faults at the start, and then there are none while messages arrive. The other 201 faults come after the last message, when the program sorts its results.

### Cost

The test program touched 100,000 new pages, 5 times in each of 2 rounds. The first of the 5 was always slower, so it is left out. Median:

| Setup | Time per page fault | Added |
| --- | ---: | ---: |
| No observer | 890 ns | - |
| Observer on another process | 964 ns | 74 ns |
| Observer on this process | 1,029 ns | 139 ns |

Page faults are rare in these workloads (about 60 in a whole run), so the cost for them is about 10us in total. Like the system call hooks, these hooks run for every process on the machine.

## Bonus: reads and writes per file, socket and pipe

**What it does.** The system call numbers say that a program called `write` 10,066 times, but not where the data went. With `--io`, the observer reports the reads, writes and `fsync` calls for each file, socket, pipe and device that the process uses:

* `calls` and `errors`
* `bytes` that were really read or written
* `buffers`: how many pieces of memory the program passed. A `readv` or `writev` call can pass many, so this shows the batching.
* `time_us`: the total time inside these calls

```console
sudo bazel-bin/observer/observer --io PID
OBSERVER_OPTIONS=--io ./run.sh io-intensive net     # the same through run.sh
```

It is off by default, because it makes every read and write a bit slower (see the cost below). Without the option, its kernel programs are not even loaded.

**How it works.** The kernel side is `observer/io.bpf.c`. It uses the start and end tracepoints of nine system calls: `read`, `pread64`, `readv`, `recvfrom`, `write`, `pwrite64`, `writev`, `sendto` and `fsync`.

1. **When a call starts,** the first argument is the file descriptor, a small number. The program looks it up in the process's table of open files (`task->files->fdt->fd[]`) and saves what it finds, together with the time.
2. **The first time it sees a file or socket,** it also reads what it is: the type, the file name, or the ports of a TCP socket.
3. **When the call ends,** its return value is the number of bytes. The program adds it to the counters of that file or socket. The counters are per CPU, so no locks are needed.

**The descriptor alone is not enough.** After `close()`, Linux gives the same number to the next file. This happens in every workload here: each socket consumer first reads `libc.so.6` as number 3, and then its socket gets number 3 too. With the number as the only key, the two would be mixed. The observer therefore looks up the file again at every call and uses the number, the inode and the device together.

**Example.** One second of `results/io/io-intensive-iovec-consumer.json`:

```json
"io":[
 {"fd":3,"type":"inet_socket","local_port":42752,"remote_port":12026,"read":{"calls":23,"errors":0,"buffers":1472,"bytes":39744,"time_us":156.1}},
 {"fd":4,"type":"file","name":"updates.log","write":{"calls":1450,"errors":0,"buffers":1450,"bytes":74599,"time_us":4623.6},"fsync":{"calls":1450,"errors":0,"time_us":991031.7}},
 {"fd":1,"type":"device","name":"null","write":{"calls":9,"errors":0,"buffers":9,"bytes":36864,"time_us":13.0}}]
```

In the real output this is one line.

### Check with known numbers

We wrote a small program that makes a fixed number of calls. It closes its first file and opens a second one, which gets the same number (8). Every count matched exactly. The output is in `results/io/check.txt`.

| Resource | Expected | Observer |
| --- | --- | --- |
| First file, number 8 | 1,000 writes, 100,000 bytes; 300 reads, 15,000 bytes; 5 `fsync` | the same |
| Second file, also number 8 | 500 `writev` with 2,000 buffers, 50,000 bytes; 7 failed reads | the same |
| Pipe | 200 writes and 200 reads, 12,800 bytes each | the same |
| UNIX socket pair | 150 sends and 150 receives, 4,800 bytes each | the same |

The workloads agree as well: 10,000 TCP messages of 27 bytes are 270,000 bytes, and 10,000 UNIX messages of 32 bytes are 320,000 bytes. The observer reports exactly these numbers.

### What it shows

We recorded the consumers again with `--io`. The files are in `results/io/`. This is how each consumer receives its messages:

| Consumer | Messages | Reads from the socket | Bytes | Messages per read | Time in these reads |
| --- | ---: | ---: | ---: | ---: | ---: |
| market-data `shm` | 100 | 0 | 0 | - | 0 ms |
| market-data `unix` | 100 | 101 | 3,200 | 1 | 0.24 ms |
| market-data `net` | 100 | 101 | 2,700 | 1 | 0.16 ms |
| io-intensive `shm` | 10,000 | 0 | 0 | - | 0 ms |
| io-intensive `unix` | 10,000 | 10,001 | 320,000 | 1 | 21.3 ms |
| io-intensive `net` | 10,000 | 10,003 | 270,000 | 1 | 14.0 ms |
| io-intensive `iovec` | 10,000 | 161 | 270,000 | 62 | 1.8 ms |
| cpu-intensive `unix` | 10,000 | 10 | 40,000 | 1,000 | 7,524 ms |
| cpu-intensive `net` | 10,000 | 10,001 | 40,000 | 1 | 7.9 ms |

And this is everything that the `io-intensive` consumers do with their messages:

![Calls and time per resource in io-intensive](plots/io-per-resource.png)

* **Same data, 62 times fewer calls.** `iovec` receives the same 270,000 bytes as `net`, but with 161 calls instead of 10,003. The time spent receiving drops from 14.0 ms to 1.8 ms.
* **It hardly matters for this program.** Receiving is at most 0.3% of the time spent in these calls. The `fsync` of `updates.log` takes 6.9 to 7.2 s, over 99%. The consumer waits about 0.7 ms for the disk to save a line of about 50 bytes.
* **The same batching is missing where it would help.** The consumer also prints one line per message, but the C library collects them: 268,894 bytes go to the standard output in 66 calls. The lines for `updates.log` are written and saved one by one, with 10,000 `write` and 10,001 `fsync` calls. Saving every 64 messages instead would remove most of the waiting, but a crash could then lose up to 64 messages. `SYNC_INTERVAL` in the workload is the setting for this. We did not change it.
* **With shared memory, the messages are not in the list at all.** The `shm` consumers read nothing except a library at the start. The data arrives through memory, which only the page faults show.
* **A long read is not always slow.** The `cpu-intensive` `unix` consumer spends 7.5 s in 10 reads. It is not receiving during that time: it waits for the producer to compute the numbers.

### Cost

The same program as in the check, but in a loop of 1,000,000 calls. Each value is the median of 10 loops.

| Setup | `getppid` (not I/O) | `read` of 1 byte from `/dev/zero` |
| --- | ---: | ---: |
| No observer | 77 ns | 100 ns |
| Observer | 279 ns | 316 ns |
| Observer with `--io` | 275 ns | 532 ns |

* **Calls that are not I/O do not get slower.** The programs are attached only to the nine calls above.
* **Each read or write gets about 216 ns slower,** which is as much as the rest of the observer adds. The most likely reason is the lookup at every call: it follows a chain of pointers through the kernel, and each step is a checked read. We did not measure the steps one by one.
* **For `io-intensive` this is small.** About 30,000 such calls cost 6.5 ms in a run of 7 s, or 0.1%. A program that makes 1,000,000 small reads per second would lose about 22% of a CPU, and that is why the option is off by default.
* **It could be cheaper.** The result of the lookup could be remembered for each descriptor until the program closes it. The observer would then also have to follow `close`, `dup2` and every other way a number can change its meaning. We chose the simple version that is always right.

The "no observer" values were measured again on their own. In the first measurement, the observer of the previous test was still shutting down, which made these calls look up to twice as slow (they are also in `check.txt`).

## Bonus: disk latency (block I/O)

**What it does.** `fsync` sometimes takes 10 ms, but the system call alone does not say whether the disk was slow or the time went somewhere else in the kernel. With `--blkio`, each summary line gets a `blkio` field: how long the disk took to serve each request, split into reads, writes, flushes (write the disk's cache to stable storage) and other requests, with the same percentiles as the system calls and the bytes moved. It is off by default. Without the flag its programs are not even loaded, so it costs nothing.

```json
"blkio":{"read":{"count":0,"bytes":0},"write":{"count":4921,"p50_us":41.0,"p90_us":65.5,"p99_us":196.6,"max_us":786.4,"bytes":27152384},"flush":{"count":3278,"p50_us":196.6,"p90_us":229.4,"p99_us":393.2,"max_us":10485.8,"bytes":0},"other":{"count":5,"p50_us":163.8,"p90_us":327.7,"p99_us":327.7,"max_us":327.7,"bytes":20480},"lost_requests":0}
```

**How it works.** The kernel side is `observer/blkio.bpf.c`, a separate BPF object like the scheduler and I/O parts.

* `block_rq_issue` runs when the block layer hands a request to the disk driver. The program saves the time in a hash map, under the address of the request's `struct request`. That address is unique while the request is in flight.
* `block_rq_complete` runs when the disk says it is done. The program looks up the start time, deletes it, and adds `now - start` to a histogram for the operation (from `cmd_flags`), with the same buckets as the system calls. It also adds the bytes.
* Requests that were already in flight when the observer started have no start time and are skipped. Requests that did not fit in the map are counted in `lost_requests`.
* **It covers the whole machine, not one process.** The disk requests for a file are often sent by kernel threads, such as writeback or the ext4 journal, not by the process that wrote the data. So this measures every disk. In our runs nothing else used the disk: there were no reads at all.

**How we measured.** We ran the `io-intensive` consumer with `--blkio`, once with `unix` and once with `net`. The files are in `results/blkio/`. On WSL the disk is a virtual disk (`/dev/sdd`), so the times include Hyper-V and the Windows SSD behind it.

| Run | `fsync` calls | Disk writes | Disk flushes | Writes per `fsync` | Flushes per `fsync` | Bytes per write |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `unix` | 9,982 | 29,506 | 19,669 | 2.96 | 1.97 | 5,528 |
| `net` | 9,990 | 29,578 | 19,718 | 2.96 | 1.97 | 5,537 |

**What it shows.**

* **Each `fsync` costs about 3 disk writes and 2 flushes.** This matches the 2 sleeps per `fsync` that the scheduler part found. The consumer writes about 51 bytes per message, but the disk receives about 16 KB per `fsync`: the data block, plus the ext4 journal. Our guess is that the 2 flushes are the journal's commit, before and after its last block, but we did not check this.
* **Most of the time of a typical `fsync` is the disk.** A write takes 41us (p50) and a flush 197us. 3 writes and 2 flushes add up to about 520us, against 655us for `fsync`. All of these are bucket tops, so this is a rough comparison.
* **The slow `fsync` calls are slow flushes.** In every second, the slowest flush took at least half as long as the slowest `fsync`, while no write took more than 1.6 ms. In all 4 seconds where an `fsync` took about 10 ms, a flush took about 10 ms too (same histogram bucket). The 21 ms `fsync` came with a 16.8 ms flush. So the outliers come from the virtual disk emptying its cache, not from the filesystem or the CPU.

## Bonus: start-up with and without cached files

**What it shows.** Trading firms prepare their systems before the market opens, so the first orders of the day do not wait for files that are still on the disk. We cannot change the workloads, so we measured what this wait costs instead. `tools/warmup.sh` runs the `market-data` `net` consumer under the observer (with `--blkio`) right after emptying the page cache, the memory where Linux keeps recently used files. Then it runs it again, with the files in memory. It did this 5 times. The files are in `results/warmup/`: `cold-N.json` with an empty page cache and `warm-N.json` with a filled one. The workload itself is unchanged.

**How it works.** Before the first run of each pair, the script calls `sync` and writes 3 to `/proc/sys/vm/drop_caches`, so the kernel forgets the files it had in memory. The next start has to read the program and its input file from the disk again. Pages that a running process still maps, such as the C library, stay in memory.

| Median of 5 runs | Files on the disk | Files in memory |
| --- | ---: | ---: |
| `execve` (start of the program) | 2,097us | 262us |
| Time blocked during the whole run | 2,508us | 176us |
| Disk read requests (`--blkio`) | 79 | 0 |
| Slowest `recvfrom` | 917us | 229us |
| System calls | 142 | 142 |
| Minor / major page faults | 64 / 0 | 65 / 0 |
| Message age, p50 | 66us | 115us |

* **Reading from the disk costs about 2 ms before the first message.** Starting the program takes 8 times longer, and the process is blocked 14 times longer, because it waits for 79 disk reads (up to 2.4 MB). With the files in memory, the disk was not read at all, or only twice.
* **The program does the same work.** It makes the same 142 system calls and almost the same page faults in both cases. There are no major faults even with an empty page cache, because the file is read while the program starts, not when it touches its memory.
* **Message age did not improve.** It was even higher with the files in memory. Earlier runs of this consumer showed message age varying from 20 to 197us from one run to the next, so 5 runs cannot show a difference here. Preparing the files helps the start, not the steady flow of messages in this workload.

**How firms do it, and what we would add if we could change the workload.** These are common techniques. We did not test them here.

* Start the process well before the market opens, so the program and its files are already in memory.
* Touch all the memory it will use and lock it with `mlock`, so no page fault happens on the first message.
* Send fake messages through the whole path, so the CPU caches and branch predictors have seen the code.
* Pin the process to a CPU that nothing else uses, so its caches stay warm.

## Bonus: message age (tick to consumer)

**What it does.** For socket consumers, the observer measures how old each message is when it arrives: from the moment the producer stamps it until the consumer's `recv` returns. It appears as `message_age` in the `syscalls` list, with the same percentiles as a system call. Messages that could not be measured are counted in `skipped_messages`.

**How it works.**

* The producers already write the time (`CLOCK_MONOTONIC`) into each message just before they send it. `bpf_ktime_get_ns()` reads the same clock, so the workloads are unchanged.
* When `recv` starts, the observer saves the address of the consumer's buffer. When `recv` returns a whole message, it reads the timestamp from that buffer with `bpf_probe_read_user()` and adds `now - timestamp` to a histogram.
* The position of the timestamp depends on the message format, so it is an argument: `observer PID unix` (32-byte message, timestamp at byte 0) or `observer PID net` (27-byte message, timestamp at byte 11).
* The histogram is stored in the `syscall_latency` map under key 511, which no system call uses.

**Example.** From `results/message-age/market-data-net-1.json`:

```json
{"name":"recvfrom","count":101,"p50_us":0.4,"p90_us":0.5,"p99_us":41.0,"max_us":163.8},
{"name":"message_age","count":100,"p50_us":57.3,"p90_us":65.5,"p99_us":81.9,"max_us":114.7}
```

### Message age in `market-data`

One run sends only 100 messages and takes a few milliseconds, so we ran each socket variant 10 times. All 2,000 messages were measured. The files are in `results/message-age/`. Every `run.sh` run of these consumers also records the age, so it is in `results/` too.

![Message age in market-data over 10 runs per variant](plots/message-age-market-data.png)

Each row is one run, with the lowest p50 at the top. A single dot means that the typical and the oldest message are in the same histogram bucket.

<details>
<summary>Exact values, in microseconds</summary>

| Run | `unix` p50 | `unix` max | `net` p50 | `net` max |
| --- | ---: | ---: | ---: | ---: |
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

</details>

* **The wait is in the socket, not in the call.** `recv` usually takes about 1us or less (p90 of 0.4 to 1.3us in 19 of the 20 runs), but half of the messages are already 20 to 229us old.
* **The age changes a lot between runs.** For UNIX sockets, the p50 goes from 41 to 229us. TCP has the lower median (53us against 107us), but the ranges overlap, so these runs do not show which one is faster.

### Message age in `io-intensive`

We ran each socket variant 3 times, with 10,000 messages per run.

![Message age in io-intensive, second by second](plots/message-age-io-intensive.png)

The observer knows only the histogram bucket of each age, so the chart shows the whole bucket. The line is the exact age that the consumer logged itself. It passes through the observer's bucket in every second of all 6 runs.

* **UNIX sockets: the age stays at about 0.1 s.** The consumer handles only about 1,500 messages per second because of `fsync`. The small socket buffer fills up and `send` makes the producer wait. About 175 messages wait in the socket at any time (1,500 per second x 0.117 s).
* **TCP: the age grows by about 1 s every second.** The kernel buffers hold all 10,000 messages, so the producer finishes in the first second and the last messages are about 6.5 s old. A bigger buffer does not deliver prices sooner. It only lets them get older.

**Check against the consumer.** The `io-intensive` consumers also log the age of every message themselves (the line in the chart). The oldest message of each run:

| IPC | Run | Measured | Skipped | Observer max | Consumer's own max |
| --- | ---: | ---: | ---: | ---: | ---: |
| `unix` | 1 | 10,000 | 0 | 234.9 ms | 219.3 ms |
| `unix` | 2 | 10,000 | 0 | 201.3 ms | 194.4 ms |
| `unix` | 3 | 10,000 | 0 | 201.3 ms | 196.0 ms |
| `net` | 1 | 9,998 | 2 | 7,516.2 ms | 6,517.8 ms |
| `net` | 2 | 9,998 | 2 | 7,516.2 ms | 6,480.6 ms |
| `net` | 3 | 9,998 | 2 | 6,442.5 ms | 6,414.0 ms |

In all 6 runs, both maximums fall in the same histogram bucket. The observer prints the top of the bucket, so it can be up to 25% higher. In each TCP run, 2 messages arrived in two pieces and were skipped.

## Bonus: latency alerts through a ring buffer

**What it does.** With `--alert-us N`, the observer prints one JSON line for every system call that takes longer than N microseconds, as soon as the call returns. The line says which call it was, which thread made it, how long it took and where the time went: how long the thread waited for a CPU (`runnable_us`) and how many times it went to sleep (`sleeps`). The `timestamp` is wall-clock time, like in the summary line, but with microseconds.

```json
{"alert":"slow_syscall","timestamp":1797078522.110829,"tid":69152,"syscall":"fsync","duration_us":1352.0,"runnable_us":0.0,"sleeps":2,"ret":0}
```

To use it, give the observer the threshold and the PID of a running program:

```console
sudo bazel-bin/observer/observer --alert-us 1000 PID
```

Without the option nothing changes: no alerts, and the summary line only gains a `dropped_alerts` counter. The files in `results/` were recorded without it.

**How it works.**

* **Threshold.** `main.c` sets the read-only global `alert_threshold_ns` before loading the program, like the target PID. The verifier sees it as a constant, so when it is 0 the alert code is removed.
* **Kernel side.** When a call returns and took longer than the threshold, the program reserves room for one `struct alert` (184 bytes, of which 136 are for the stack) in a `BPF_MAP_TYPE_RINGBUF` map of 256 KB (`bpf_ringbuf_reserve()`), fills it in and hands it to user space (`bpf_ringbuf_submit()`). If user space has fallen behind and the buffer is full, the reserve fails and the alert is counted in `dropped_alerts`.
* **Where the time went.** The kernel keeps two counters for each thread in its `task_struct`: the total time it waited for a CPU (`sched_info.run_delay`) and how many times it went to sleep by itself (`nvcsw`). The observer reads both when the call starts and when it returns. The difference belongs to this call. It reads them only when alerts are on.
* **User side.** The main loop used to `sleep()` for 1 second between samples. Now it waits in `ring_buffer__poll()` until the next sample is due. The wait ends early for each alert, which is printed at once. The summary line still comes once per second.
* **Dashboard.** It only reads lines with `syscall_duration_histogram`, so it skips the alerts.

**Check.** A call of 1 ms or more lands in the last two buckets of `syscall_duration_histogram`. With a 1 ms threshold, every run below has exactly as many alerts as calls in those buckets, and no alert was dropped. The files are in `results/alerts/`.

| Consumer | Threshold | Calls | Alerts | Calls of 1 ms or more | Dropped |
| --- | ---: | ---: | ---: | ---: | ---: |
| `io-intensive` `unix` | 1 ms | 30,110 | 248 | 248 | 0 |
| `io-intensive` `net` | 1 ms | 30,112 | 203 | 203 | 0 |
| `io-intensive` `unix`, busy CPUs | 1 ms | 30,110 | 4,535 | 4,535 | 0 |
| `market-data` `net` | 100us | 142 | 3 | - | 0 |

### What the alerts show

**`io-intensive`, idle machine.** Of the 248 alerts with UNIX sockets, 247 are `fsync` and one is the `execve` that starts the program. The slow `fsync` calls took 1,221us in the median and 9.9 ms at most. Each one slept 2 or 3 times, and together they waited for a CPU for 0.19 ms out of 360 ms. So `fsync` is slow because it waits for the disk, not for a CPU. TCP looks the same (202 slow `fsync`, median 1,267us).

**`io-intensive`, busy machine.** We ran the same consumer next to two busy loops per CPU.

* The run took 24 s instead of 8, and the calls over 1 ms went from 248 to 4,535.
* The median slow `fsync` went from 1.2 ms to 3.9 ms, and the slowest took 132 ms. 4,056 of the 4,521 slow `fsync` calls waited for a CPU at some point, but only for 1.7 s of their 17.8 s in total. Most of the extra time is still spent asleep. Our guess is that the kernel threads that write to the disk also wait for a CPU, but we did not check this.
* 13 `write` calls also became slow. None of them slept. Three lost most of their time waiting for a CPU. This is the case the alerts are made for: a `write` usually takes about 20us in this run, but the one below took 7.9 ms, and the alert shows that 6.6 ms of it was waiting for a CPU.
* The alerts do not explain every call. The other 10 slow `write` calls took 1.1 to 1.7 ms, and 9 of them show no waiting at all. We do not know why. The host may have taken the CPU away from the virtual machine.

```json
{"alert":"slow_syscall","timestamp":1797078590.512185,"tid":69600,"syscall":"write","duration_us":7901.9,"runnable_us":6565.2,"sleeps":0,"ret":52}
```

**`market-data` `net`, 100us.** There are 3 alerts: `execve` (1.9 ms), `connect` (111us) and the first `recvfrom` (301us). That `recvfrom` slept once and returned 27 bytes, one message: the consumer was waiting for the producer's first price. No later `recvfrom` took 100us.

**Cost.** In the `getppid()` loop of the next section (median of 5 rounds), a call took 239.6 ns with the observer and 253.6 ns with `--alert-us 1000`. This was a separate measurement, so compare these two numbers only with each other. Reading the two counters at every call start costs about 14 ns. Sending an alert costs more, but only slow calls send one. This was measured before the stack was added. The stack is read only for calls that send an alert.

### Stack of each slow call

**What it does.** Each alert also has a `stack` field: the place in the program where the slow call was made. It is a list of up to 16 return addresses, the innermost first.

**How it works.** While it fills the alert, the kernel side calls `bpf_get_stack()` with `BPF_F_USER_STACK`. The kernel follows the chain of frame pointers on the program's stack. If the stack cannot be read, the list is empty and the alert is still sent.

**Example.** One `fsync` of `io-intensive` with UNIX sockets:

```json
"syscall":"fsync","duration_us":1265.4,"stack":["0x7556788a04c6","0x75567892c5a2","0x6464cf60cfa9","0x75567882a601","0x75567882a718","0x6464cf60c345"]
```

The addresses that start with `0x7556` are in the C library, and the ones that start with `0x6464` are in the consumer: the place in `main` that calls `fsync`, and the start of the program.

**Limits.** The observer prints addresses, not function names. For names, it would also need the memory map of the process and the symbols of the program, as in `addr2line`. Code that was built without frame pointers can give fewer frames. On Ubuntu 24.04, for example, the list for `fsync` goes from the C library directly to the code that starts `main`: the place in `main` itself is missing, because the small `fsync` function in that C library does not save a frame. The example above is from a machine with a newer C library, where it is included. `results/alerts/io-intensive-unix-consumer-stack.json` is a run with this field, recorded on Ubuntu 24.04. The other files in that folder are older and do not have it.

### Top N slowest calls in each interval

**What it does.** With `--top N` (1 to 32) next to `--alert-us`, each summary line ends with a `slowest` list: the N slowest calls of that second, slowest first, with the same fields as an alert. Without `--top`, the summary line does not change.

```json
"slowest":[{"timestamp":1797082376.711235,"tid":87208,"syscall":"fsync","duration_us":2636.4,"runnable_us":0.0,"sleeps":2,"ret":0},{"timestamp":1797082376.651263,"tid":87208,"syscall":"fsync","duration_us":2320.4,"runnable_us":0.0,"sleeps":2,"ret":0}, ...]
```

**How it works.** It is built in user space from the alerts, so the kernel side has no new map and no locks. `alerts.c` keeps an array of at most N alerts, sorted from slowest to fastest. Each alert from the ring buffer goes into its place, like one step of insertion sort. When the array is full, a new alert replaces the fastest one only if it is slower. Each summary prints the array and empties it.

**Limit.** It only sees calls over the `--alert-us` threshold, because only those reach user space. If fewer than N calls in a second are over the threshold, the list is shorter. `--top` without `--alert-us` is refused, because then no call would reach it.

**Check.** We ran the `io-intensive` `unix` consumer with `--alert-us 1000 --top 5`, once on an idle machine and once next to two busy loops per CPU. For every second, we computed the 5 slowest from that second's alert lines and compared them with `slowest`. They were the same in all 6 seconds of the idle run and all 31 seconds of the busy run. The files are `results/alerts/io-intensive-unix-consumer-top5*.json`.

**What it shows.**

* **Idle machine.** All 30 entries are `fsync` calls that slept twice and almost never waited for a CPU. The slowest call of each second took 2.4 to 10.0 ms, while the median `fsync` takes about 0.7 ms. So the worst cases are the disk, as in the alerts above.
* **Busy machine.** The busy loops stopped after 30 s, so the last 2 of the 31 seconds were idle. In the other 29, the slowest call of each second took 11.9 to 144 ms. In 100 of the 155 entries, the call waited for a CPU for more than 1 ms. In 80 of those 100, that wait is within 0.25 ms of 4, 8 or 12 ms. The kernel is built with `CONFIG_HZ=250`, so one scheduler tick is 4 ms. Our guess is that the woken thread waits for one or more ticks before it gets a CPU, but we did not check this.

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
* The `io-intensive` consumer makes about 4,000 calls and 3,000 context switches per second, so the observer costs it about 0.1% of one CPU. A process making 1,000,000 calls per second would lose about 19%.

The scheduler part does not run on system calls, so it adds nothing measurable there (261.7 ns against 260.9 ns, median of 5 rounds). It runs at every context switch. To measure that, two processes on the same CPU sent a byte back and forth through pipes 300,000 times. Each round trip needs 2 context switches and 4 system calls:

| Setup | Time per round trip | Added by the scheduler part |
| --- | ---: | ---: |
| No tracer | 1,761.1 ns | - |
| Observer, without the scheduler part | 2,579.2 ns | - |
| Observer, with the scheduler part | 2,851.3 ns | 272.1 ns |
| Watching another process, without the scheduler part | 2,274.0 ns | - |
| Watching another process, with the scheduler part | 2,465.3 ns | 191.3 ns |

This is about 0.14us per context switch for the observed process, and 0.1us for every other process. We did not measure the cost of the message age hooks, which run only on `recvfrom`.

## Bonus: comparison with strace, perf and bpftrace

**What we compared.** Linux already has tools that can watch system calls. We gave four of them the same job, counting and timing every system call of one process:

| Tool | How we ran it | How it works |
| --- | --- | --- |
| Our observer | `observer PID` | eBPF programs count inside the kernel. Once per second we read the totals. |
| `bpftrace` 0.20 | a short script with a duration histogram for each call | The same idea as ours, written in a small script language. |
| `perf trace` 6.8 | `perf trace -s -p PID` | The kernel sends every event to `perf`, which counts them. |
| `strace` 6.8 | `strace -f -c -p PID` | Stops the process at the start and at the end of every call. |

The output is in `results/compare/`.

### Cost per call

This is a loop of 1,000,000 calls (20,000 with `strace`, because it is so slow). Each value is the median of 10 loops, or 5 in the last column.

| Tool | `getppid` | `read` of 1 byte | `getppid` in a process that is **not** watched |
| --- | ---: | ---: | ---: |
| No tool | 73 ns | 99 ns | 75 ns |
| `bpftrace` | 251 ns | 282 ns | 139 ns |
| **Our observer** | **283 ns** | **317 ns** | **177 ns** |
| Our observer with `--io` | 282 ns | 534 ns | not measured |
| `perf trace -s` | 6,239 ns | 5,570 ns | 82 ns |
| `strace -c` | 52,360 ns | 51,834 ns | 74 ns |

![Time per call with each tool](plots/tool-cost.png)

* **We add about 210 ns to each call. `perf trace` adds about 6,200 ns and `strace` about 52,300 ns.** That is 29 and 249 times more.
* **`bpftrace` is slightly cheaper than we are,** by about 32 ns per call. It does less at each call: our observer also checks the PID namespace, keeps more detailed histograms, counts errors and can look for slow calls.
* **We are the most expensive for processes that we do not watch.** Our programs run at every system call of the machine and first have to check which process it is. This adds about 102 ns, against 65 ns for `bpftrace`. `perf` and `strace` attach to one process, so the others pay almost nothing. On a machine with many busy processes, this is our main disadvantage.

These numbers are a little higher than in the section above (283 ns against 262 ns). They were measured later, with a newer version of the observer. This is also why `strace` is about 250 times more expensive here and about 300 times there.

### The same workload with each tool

We ran the `io-intensive` `net` consumer with each tool attached before its first call. Here `updates.log` is in memory, so `fsync` is almost free and the run time shows the cost of the tools instead of the speed of the disk. The time is the median of 3 runs. The counts are from the last run of each tool.

| Tool | Run time | `write` | `recvfrom` | `fsync` | All calls |
| --- | ---: | ---: | ---: | ---: | ---: |
| No tool | 10 ms | - | - | - | - |
| Our observer | 19 ms | 10,066 | 10,002 | 10,001 | 30,111 |
| `bpftrace` | 19 ms | 10,066 | 10,002 | 10,001 | 30,107 |
| `perf trace -s` | 191 ms | 10,042 | 9,945 | 9,971 | 30,001 |
| `strace -c` | 1,610 ms | 10,066 | 10,003 | 10,001 | 30,112 |

* **Our counts are right.** They match `strace` for every system call except `recvfrom`, where there is one more. Each tool watched its own run, and TCP sometimes delivers a message in two parts, so this number changes a little between runs.
* **`bpftrace` misses 4 calls** because we selected the process by its name. The first 4 calls (3 `rt_sigaction` and the `execve`) happen while the process is still called `bash`.
* **`perf` loses events.** It has to carry every event out of the kernel, and at this speed it cannot keep up: about 110 of the 30,111 calls are missing. In the loop of 5,000,000 calls it lost between 4,000 and 27,000, and only one of the 4 results has a warning about it. We count inside the kernel, so there is nothing to lose on the way.
* **`strace` also changes what it measures.** A `write` takes 0.3us (the median in our observer). `strace -c` reports 10us, and `strace -c -w` reports 25us. Most of this is the cost of stopping the process, not of the call.
* **With the real disk, the difference is smaller.** A run then takes about 7 s, so even the 1.6 s of `strace` is hidden behind the waiting. It matters for programs that make many fast calls, such as a market data consumer.

### What each tool can show

This compares the commands above, not everything the tools can do. `bpftrace` is a language, so most of these could be added by writing a script, and `perf` has other commands for some of them.

| | Our observer | `bpftrace` script | `perf trace -s` | `strace -c` |
| --- | --- | --- | --- | --- |
| Number of calls and errors | yes | calls only | yes | yes |
| How long calls take | p50, p90, p99, max | histogram, each bucket twice as wide as the last | min, average, max | average |
| Output while the process runs | every second, JSON | at the end | at the end | at the end |
| Running, blocked, waiting for a CPU | yes | no | no | no |
| Page faults and memory | yes | no | no | no |
| Reads and writes per file or socket | yes, with `--io` | no | no | no |
| Age of each market data message | yes | no | no | no |
| Arguments of each call | no | no | yes, without `-s` | yes, without `-c` |
| Works with the PID shown inside WSL | yes | **no** | yes | yes |

The last line was a surprise. When we selected the process with `pid == PID` in `bpftrace`, it reported nothing at all. WSL runs Ubuntu in its own PID namespace, so the process has a different number in the kernel. Our observer handles this (see the design notes), and the process name works in `bpftrace`.

### Which one to use

* **`strace`** to find out why a program fails. It shows every call with its arguments and needs no preparation. Never on a program whose speed matters.
* **`perf trace`** for a quick look at one process, when a few microseconds per call and some lost events are acceptable.
* **`bpftrace`** to answer one new question quickly. It is as cheap as our observer, but you write the script and read its text output.
* **Our observer** to watch one process all the time: low cost, exact counts, and the system calls, the scheduler, memory and messages together, once per second.

## Bonus: live dashboard

The JSON lines are exact, but hard to follow while a program runs. The dashboard draws them as they arrive, so changes are visible within a second or two.

![The dashboard replaying three recorded io-intensive runs](dashboard/screenshot.png)

The picture replays three files from `results/`: the `io-intensive` consumer with `net`, `unix` and `shm`. It shows the main findings of this report together:

* With TCP, messages get older every second, up to 7.5 s. With UNIX sockets they stay near 0.1 s.
* In all three variants the process is blocked about 95% of the time, and `fsync` is the reason.
* Only `shm` uses `futex`.

### How to run it

```console
./dashboard/live.sh                                  # io-intensive net and unix, then sleeping against spinning, in a loop
./dashboard/live.sh market-data-net io-intensive-shm # only these
./dashboard/live.sh --replay                         # recorded results, without root
```

Close the window to stop. It needs a desktop with X11 or XWayland and OpenGL 3.3. The first build downloads the libraries and takes about a minute.

### How it works

* **The observer is still only C, eBPF and libbpf.** The dashboard is a separate C++ program that reads the observer's output through a pipe. It uses Dear ImGui, ImPlot and GLFW.
* **It has its own Bazel module** in `dashboard/`, so building the observer does not download or need any graphics library. Bazel builds the libraries from source, including the X11 ones, so it does not depend on the packages of one distribution. We built and ran it only on Ubuntu 24.04.
* **The heat map** needs more detail than the 5 buckets of `syscall_duration_histogram`. The observer now also prints `duration_buckets`: pairs of bucket number and calls, with 4 buckets for each power of two. The kernel program already counted them for the percentiles, so nothing was added there. Most files in `results/` are older and do not have this field, so a replay of them shows the 5 wide buckets. The `shm-futex` and `shm-poll` files have it.
* **Message age** uses a logarithmic axis, because it goes from microseconds to seconds.

### Does it disturb the program we measure?

`live.sh` gives the consumer, the producer, the observer and the dashboard different CPUs, if the machine has at least 8. The dashboard redraws 20 times per second and uses about 3% of one CPU with a graphics card, or 42% without one.

We ran the `cpu-intensive` `net` consumer 10 times with the dashboard open and 10 times without it, in alternating order and without the observer. Medians:

| | Run time | CPU time | Times interrupted |
| --- | ---: | ---: | ---: |
| Without the dashboard | 8.02 s | 8.03 s | 30 |
| With the dashboard | 8.38 s | 8.37 s | 22 |

* The consumer is not interrupted more often, so the pinning works.
* It still needs about 4% more CPU time. Our guess is that the programs share the cache and the power limit of the processor, but we did not verify this.
* This is why `run.sh` does not use the dashboard, and every number in this report was measured without it.

## Bonus: plotting script

`tools/plot_results.py` reads `results/` and draws every chart in this report into `plots/`. It needs Python 3 and matplotlib. New runs are written to `output/`. To draw them, copy the files to `results/` first:

```console
python3 tools/plot_results.py
```

## Design notes

* **PID namespaces.** Inside WSL or a container, the kernel's global PID is different from the one the user sees, and the original comparison never matched. The observer uses `bpf_get_ns_current_pid_tgid()` to compare the PID as seen from its own namespace.
* **Stopping.** The observer stops by itself once the process is gone. Each second, before it reads the maps, it checks the PID with `kill(pid, 0)`, which sends no signal. If the process has exited, it prints the last alerts and the last interval, then exits with status 0. `--duration N` stops it after N seconds, and Ctrl-C still works.
* **Per-CPU counters.** Each CPU updates its own copy without locks, and `main.c` adds them up once per second.
* **Unmatched exits.** These are calls that were already running when the observer attached, or new threads returning from a `clone()` they never entered. We confirmed the second case with 2 and 8 threads.
* **Cleanup.** `exit()` never returns, so its start time is deleted when the thread ends. Otherwise the map would slowly fill up.
* **Five BPF files.** The scheduler, the memory, the I/O and the disk part have their own BPF objects (`scheduler.bpf.c`, `memory.bpf.c`, `io.bpf.c` and `blkio.bpf.c`), so each file does one job. The scheduler hooks check the thread they receive as an argument, because the current thread is often a different one.
* **Memory for the histograms.** The memory for all `syscall_latency` rows is reserved when the observer starts, about 11 MB on 20 CPUs. Before, each row was allocated inside the kernel program when its key was first used, which can fail. In an early test, 48 of 100 message ages were lost this way. In all 28 recorded runs directly in `results/`, the percentiles now cover every system call.

## Limits

* Each combination ran once, so small timing differences are not meaningful.
* A call's duration includes time spent sleeping or waiting for a CPU. The `scheduler` field separates them for the whole process. The alerts separate them for each call, but only for calls over the threshold.
* An alert's `runnable_us` comes from the kernel's own counter. As shown in the section about running, blocked and waiting, that counter hides most of the wait after a wake-up on an idle CPU, so `runnable_us` can be too low. The `scheduler` field does not have this problem. Time that the host takes from the virtual machine is not included either.
* We ran inside a virtual machine. If the host takes the CPU away from it, the observer still counts that time as running.
* If a thread was already running when the observer attached, its time is counted from its next context switch. `run.sh` avoids this by starting the process paused.
* Page faults are counted only when a thread of the process causes them itself. If the kernel touches its memory for it from another thread, they are missed.
* `--io` does not count `recvmsg`, `sendmsg`, `sendfile`, `io_uring` or files that are mapped into memory. The workloads do not use them for their messages. Bytes written to a file have reached the kernel, not yet the disk.
* The memory in use is read once per second, so a short peak in between is not seen.
* `--blkio` measures every disk of the machine, not one process, because the kernel often sends the requests for a process from its own threads. It also counts only from the moment the driver gets the request, so time spent in the block layer's queue is not included.
* Percentiles are rounded up to the end of their bucket, so they can be up to 25% too high.
* The tracepoints run for every process on the machine, so processes we do not watch also pay about 0.1us per system call.
* Message age needs a consumer that reads whole messages with `recv`. It does not cover `shm`, `iovec` (which uses `readv`) or `cpu-intensive` (no timestamp).
