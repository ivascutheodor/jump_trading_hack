# eBPF Market Data Observer: short version

We built a tool that attaches to a running program and shows, every second, what the Linux kernel does for it. Then we used it to find out why some ways of moving market data are faster than others.

This is the version for presenting. Every title links to the full section in [REPORT.md](REPORT.md), with the method, the checks and the limits.

**Contents:** [Project](#the-project) · [How to run it](#how-to-run-it) · [What we did](#what-we-did) · [The three questions](#the-three-questions) · [Our own ideas](#our-own-ideas) · [Bonuses from the list](#bonuses-from-the-list)

## The project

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
├── tools/                  plotting script, cold and warm start test
├── run.sh                  runs a workload with the observer
├── results/  plots/        recorded data and charts
└── market-data/  cpu-intensive/  io-intensive/     given workloads, not modified
```

Files that end in `.bpf.c` run inside the kernel. The others are normal programs.

## How to run it

```console
bazel build //...
./run.sh io-intensive net                              # run a workload with the observer
sudo bazel-bin/observer/observer [options] PID         # or watch any running program
```

`run.sh` takes a workload (`market-data`, `cpu-intensive`, `io-intensive`) and a way to send messages (`shm`, `unix`, `net`, `iovec`, `shm-futex`, `shm-poll`). The result is written to `results/`.

**Options of the observer.** All are off by default. With `run.sh`, put them in a variable: `OBSERVER_OPTIONS="--io" ./run.sh io-intensive net`.

| Option | What it does |
| --- | --- |
| `--alert-us N` | Prints a line at once for every call slower than N microseconds, and says why it was slow |
| `--top N` | Also lists the N slowest calls of each second. Needs `--alert-us` |
| `--io` | Shows how much is read and written for each file, socket or pipe |
| `--blkio` | Shows how long the disk takes for each request |
| `--duration N` | Stops after N seconds |
| `unix` or `net` after the PID | Also measures how old each message is when it arrives. `run.sh` adds it by itself |

**Other scripts:**

| Script | What it does |
| --- | --- |
| `./dashboard/live.sh` | Runs workloads and draws the results live. With `--replay` it plays recorded results, without root |
| `./wait-modes/compare.sh` | Compares sleeping and spinning, without root |
| `sudo tools/warmup.sh` | Compares a cold start with a warm start |
| `python3 tools/plot_results.py` | Draws the charts again. Needs matplotlib |

## What we did

The required observer (TODO 1 to 6) is complete. On top of it, we cover **18 of the 22 bonus items** in the assignment (15 fully and 3 in part) and added **5 ideas of our own**. One feature often covers several items of the list, so there are fewer titles than items. The most important ones come first.

**Our own ideas,** not on the list of the assignment:

| | What we found |
| --- | --- |
| 1. [Spin instead of sleep](#1-spin-instead-of-sleep) | A typical message arrives **75 times faster**: 0.17us instead of 13us |
| 2. [Live dashboard](#2-live-dashboard) | Shows the problem while it happens |
| 3. [Percentiles](#3-percentiles) | `fsync` is the slow call, 250 times slower than `write` |
| 4. [Cold start against warm start](#4-cold-start-against-warm-start) | A cold start costs 2 ms. Warming up removes it |
| 5. [Sees programs other observers miss](#5-sees-programs-other-observers-miss) | Catches programs that run for only 5 ms, and works in WSL and containers |

**Bonuses from the list** in the assignment:

| | Items of the list that it covers | What we found |
| --- | --- | --- |
| 6. [Message age](#6-message-age) | message latency | With TCP, prices can be more than 6 s old when they arrive |
| 7. [Comparison with other tools](#7-comparison-with-strace-perf-and-bpftrace) | comparison with `strace`, `perf trace` and `bpftrace` | The same counts as `strace`, about 250 times cheaper |
| 8. [Alerts and top N](#8-alerts-and-top-n-slowest-calls) | ring buffer · latency alerts · top N slowest calls · extra CPU load | Tells if a slow call waited for the disk or for a CPU |
| 9. [Running, blocked or waiting](#9-running-blocked-or-waiting-for-a-cpu) | CPU time and usage · context switches and migrations · waiting for a CPU · off-CPU time | `io-intensive` is blocked 95% of the time: the disk is the limit |
| 10. [Reads and writes per file](#10-reads-and-writes-per-file-and-socket) | I/O per file, socket or pipe | The same data with 62 times fewer calls |
| 11. [Page faults and memory](#11-page-faults-and-memory) | page faults · RSS memory | Makes shared memory visible: 50,000 messages, 4 page faults |
| 12. [Disk latency](#12-disk-latency) | block I/O latency | Each `fsync` costs 3 disk writes and 2 flushes |
| 13. [Cost of the observer](#13-cost-of-the-observer) | overhead of the observer | About 0.2us per system call |
| 14. [Plotting script](#14-plotting-script) | plotting script | Draws every chart |
| [Percentiles](#3-percentiles) and [options](#how-to-run-it), shown above | numbers per system call · command line options | |

**Done in part:** command line options (`--duration`, but no interval or output file), new scenarios (extra CPU load, but no bursts or several consumers) and application metrics (message latency, but no queue depth).

**Not done:** events when threads start and end, stack traces of slow calls, watching several processes at once, and log levels.

## The three questions

[Full answers](REPORT.md#questions)

| System calls per message | `shm` | `unix` | `net` | `iovec` |
| --- | ---: | ---: | ---: | ---: |
| market-data | 0.9 | 2.9 | 2.9 | - |
| cpu-intensive | 0.002 | 0.01 (sends in batches) | 2.0 | - |
| io-intensive | **5.0** | 4.0 | 4.0 | **2.1** |

* **Which one makes the most system calls?** Usually sockets: one `send` and one `recv` per message. In `io-intensive` it is shared memory, because the buffer is always full: the producer sleeps until there is room, and the consumer has to wake it up (`futex`).
* **Why is `shm` different?** Both programs use the same memory, so the kernel does not carry the data. It is only needed for waiting.
* **How does the histogram change?** In `cpu-intensive`, almost every call takes less than 10us. In `io-intensive`, about 10,000 calls take 100us or more. Almost all of them are `fsync`, which waits for the disk.

![Duration histograms for io-intensive](plots/histogram-io-intensive.png)

## Our own ideas

### 1. Spin instead of sleep

[Full section](REPORT.md#headline-change-wait-for-messages-by-spinning-instead-of-sleeping)

A consumer with nothing to read normally sleeps until the kernel wakes it up. We added a second way: it stays awake and keeps checking. It is like standing at the door instead of waiting for the doorbell.

| Typical latency (p50) | Sleep | Spin |
| --- | ---: | ---: |
| market-data | 12.9us | **0.17us** |
| cpu-intensive | 47.7us | **0.19us** |
| CPU used, market-data | 1.7% | **100%** |

![Latency of both wait modes](plots/wait-modes.png)

**The price is a whole CPU core.** It also needs that core for itself: with another program on the same CPU, spinning becomes slower than sleeping (51us against 2.7us). The slowest messages (p99.9) do not always get better either.

### 2. Live dashboard

[Full section](REPORT.md#bonus-live-dashboard)

Draws the observer's output while the programs run: system calls, latency, message age and thread states.

![The dashboard replaying three recorded io-intensive runs](dashboard/screenshot.png)

It is a separate program on its own CPU. The consumer still needs about 4% more CPU time while the window is open, so we never use it when we measure.

### 3. Percentiles

[Full section](REPORT.md#bonus-latency-percentiles-per-system-call)

The list asks for numbers per system call. We went further, because an average hides the few slow calls, and those matter most in trading. For each system call we report p50, p90, p99 and the maximum. p99 means that 99% of the calls were at least this fast. The kernel only keeps counters in small steps, so this is cheap, and a value can be at most 25% too high.

![p50 and p99 of the main calls in io-intensive](plots/percentiles-io-intensive.png)

A typical `fsync` takes about 0.7 ms, and receiving a message about 2us. A faster way to send messages would not help this program.

### 4. Cold start against warm start

[Full section](REPORT.md#bonus-cold-start-against-warm-start)

Trading firms start their programs before the market opens. We measured what they avoid: we made the kernel forget its cached files and started the consumer, then started it again.

| Median of 5 runs | Cold | Warm |
| --- | ---: | ---: |
| Starting the program | 2,097us | 262us |
| Disk reads | 79 | 0 |

It helps only at the start. The messages after it did not arrive faster.

### 5. Sees programs other observers miss

Full sections: [`run.sh`](REPORT.md#changes-to-runsh), [PID namespaces](REPORT.md#design-notes)

* **Very short programs.** `market-data` ends after about 5 ms, before an observer can attach. `run.sh` now starts the program paused, attaches the observer and then lets it run, so we see it from its first system call.
* **WSL and containers.** There, a process has one number for you and another one for the kernel. The code we were given compared the two and never found the process. Our observer translates the number. Filtering by process number in `bpftrace` found nothing here.

## Bonuses from the list

### 6. Message age

[Full section](REPORT.md#bonus-message-age-tick-to-consumer)

How old is a price when the consumer gets it? The producer already writes the time into each message. The observer reads it when `recv` returns.

![Message age in io-intensive, second by second](plots/message-age-io-intensive.png)

* **TCP:** up to 6.5 s old. Its large buffer holds all 10,000 messages while the consumer is busy.
* **UNIX sockets:** about 0.1 s, because the small buffer makes the producer wait.

`recv` itself takes about 2us in both cases. **The call is fast, but the data is old.** A bigger buffer does not deliver prices sooner.

### 7. Comparison with strace, perf and bpftrace

[Full section](REPORT.md#bonus-comparison-with-strace-perf-and-bpftrace)

![Time per call with each tool](plots/tool-cost.png)

* `strace` stops the program twice for every call. `perf` sends every event out of the kernel and loses some. We count inside the kernel.
* `bpftrace` uses the same technology and is slightly cheaper. It needs a script, and ours showed only counts and times.
* **Our weak point:** programs that we do not watch also get about 0.1us slower per call.

### 8. Alerts and top N slowest calls

[Full section](REPORT.md#bonus-latency-alerts-through-a-ring-buffer)

Prints every slow call at once, with the reason. This `write` took 7.9 ms, and for 6.6 ms of it the program was waiting for a free CPU:

```json
{"alert":"slow_syscall","syscall":"write","duration_us":7901.9,"runnable_us":6565.2,"sleeps":0, ...}
```

The kernel sends the alerts through a ring buffer, and none were lost in our runs. `--top N` also lists the slowest calls of each second.

### 9. Running, blocked or waiting for a CPU

[Full section](REPORT.md#bonus-running-blocked-or-waiting-for-a-cpu)

Says where the time of a program goes. It also counts context switches and moves between CPUs.

![Share of time running, blocked and waiting for a CPU](plots/thread-states.png)

* `io-intensive` is blocked about 95% of the time, so a faster CPU would not help.
* `cpu-intensive` with `shm` makes 43 system calls and looks idle, but uses a full CPU.

### 10. Reads and writes per file and socket

[Full section](REPORT.md#bonus-reads-and-writes-per-file-socket-and-pipe)

| Receiving 10,000 messages | Calls | Bytes | Time |
| --- | ---: | ---: | ---: |
| `net` | 10,003 | 270,000 | 14.0 ms |
| `iovec` | 161 | 270,000 | 1.8 ms |
| `shm` | 0 | 0 | 0 ms |

Over 99% of the read and write time still goes into the `fsync` of one file, `updates.log`.

### 11. Page faults and memory

[Full section](REPORT.md#bonus-page-faults-and-memory-in-use)

Shared memory needs no system calls, so a normal observer sees nothing. But the first time a program touches a page of memory, the kernel has to step in. We count these page faults and the memory in use.

![Shared memory of the cpu-intensive shm consumer](plots/shared-memory-cpu-intensive.png)

Each step is new data that the consumer reached. The cost is paid once per page, not once per message.

### 12. Disk latency

[Full section](REPORT.md#bonus-disk-latency-block-io)

Shows why `fsync` is slow. Each one costs about 3 disk writes (41us each) and 2 flushes (197us each). When an `fsync` takes 10 ms, a flush takes 10 ms too, so the cause is the disk and not our program.

### 13. Cost of the observer

[Full section](REPORT.md#bonus-cost-of-the-observer)

| Added to | Cost |
| --- | ---: |
| Each system call | about 0.2us |
| Each context switch | 0.14us |
| Each page fault | 0.14us |
| Each read or write, with `--io` | another 0.22us |

For `io-intensive` this is about 0.1% of one CPU.

### 14. Plotting script

[Full section](REPORT.md#bonus-plotting-script)

`tools/plot_results.py` reads `results/` and draws every chart on this page, except the picture of the dashboard.
