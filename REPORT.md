# eBPF Market Data Observer: Report

We built a tool that attaches to a running program and shows, every second, what the Linux kernel does for it. Then we used it to find out why some ways of moving market data are faster than others.

Each part links to its full section in [DETAILED_REPORT.md](DETAILED_REPORT.md), which has all the numbers, the checks and the limits.

**Contents:** [Project](#the-project) · [How to run it](#how-to-run-it) · [What we did](#what-we-did) · [The three questions](#the-three-questions) · [Our own ideas](#our-own-ideas) · [Bonuses from the list](#bonuses-from-the-list) · [How we used AI](#how-we-used-ai)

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
├── tools/                  plotting script, start-up test
├── run_all.sh              compiles everything, runs every workload and checks it
├── run.sh                  runs one workload with the observer
├── results/  plots/        our recorded data and charts
├── output/                 new runs go here, so results/ never changes
├── REPORT.md               this report
├── DETAILED_REPORT.md      every feature in full detail
├── README.md               the assignment, and how to run our solution
└── market-data/  cpu-intensive/  io-intensive/     given workloads, not modified
```

Files that end in `.bpf.c` run inside the kernel. The others are normal programs.

## How to run it

```console
./run_all.sh                                           # compile and run everything, about 5 minutes
./run.sh io-intensive net                              # compile and run one workload with the observer
sudo bazel-bin/observer/observer [options] PID         # or watch any running program
```

`run.sh` takes a workload (`market-data`, `cpu-intensive`, `io-intensive`) and a way to send messages (`shm`, `unix`, `net`, `iovec`, `shm-futex`, `shm-poll`). The result is written to `output/`. The data we submit is in `results/`, and no script changes it. What has to be installed first is in the [README](README.md#setup).

**Options of the observer.** All are off by default. With `run.sh`, put them in a variable: `OBSERVER_OPTIONS="--io" ./run.sh io-intensive net`.

| Option | What it does |
| --- | --- |
| `--alert-us N` | Prints a line at once for every call slower than N microseconds: why it was slow, and where in the program it was made |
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
| `sudo tools/warmup.sh` | Compares starting a program with and without its files in memory |
| `python3 tools/plot_results.py` | Draws the charts again. Needs matplotlib |

## What we did

The required observer (TODO 1 to 6) is complete. On top of it, we cover **19 of the 22 bonus items** in the assignment (16 fully and 3 in part) and added **5 ideas of our own**. One feature often covers several items of the list, so there are fewer titles than items. The most important ones come first.

**Our own ideas,** not on the list of the assignment:

| | What we found |
| --- | --- |
| 1. [Spin instead of sleep](#1-spin-instead-of-sleep) | A typical message arrives **75 times faster**: 0.17us instead of 13us |
| 2. [Live dashboard](#2-live-dashboard) | Shows the problem while it happens |
| 3. [Percentiles](#3-percentiles) | `fsync` is the slow call, 250 times slower than `write` |
| 4. [Start-up with and without cached files](#4-start-up-with-and-without-cached-files) | Starts **8 times faster** when its files are already in memory |
| 5. [Sees programs other observers miss](#5-sees-programs-other-observers-miss) | Catches programs that run for only 5 ms, and works in WSL and containers |

**Bonuses from the list** in the assignment:

| | Items of the list that it covers | What we found |
| --- | --- | --- |
| 6. [Message age](#6-message-age) | message latency | With TCP, prices can be more than 6 s old when they arrive |
| 7. [Comparison with other tools](#7-comparison-with-strace-perf-and-bpftrace) | comparison with `strace`, `perf trace` and `bpftrace` | The same counts as `strace`, about 250 times cheaper |
| 8. [Alerts and top N](#8-alerts-and-top-n-slowest-calls) | ring buffer · latency alerts · top N slowest calls · stack of slow calls · extra CPU load | Tells if a slow call waited for the disk or for a CPU |
| 9. [Running, blocked or waiting](#9-running-blocked-or-waiting-for-a-cpu) | CPU time and usage · context switches and migrations · waiting for a CPU · off-CPU time | `io-intensive` is blocked 95% of the time: the disk is the limit |
| 10. [Reads and writes per file](#10-reads-and-writes-per-file-and-socket) | I/O per file, socket or pipe | The same data with 62 times fewer calls |
| 11. [Page faults and memory](#11-page-faults-and-memory) | page faults · RSS memory | Makes shared memory visible: 50,000 messages, 4 page faults |
| 12. [Disk latency](#12-disk-latency) | block I/O latency | Each `fsync` costs 3 disk writes and 2 flushes |
| 13. [Cost of the observer](#13-cost-of-the-observer) | overhead of the observer | About 0.2us per system call |
| 14. [Plotting script](#14-plotting-script) | plotting script | Draws every chart |
| [Percentiles](#3-percentiles) and [options](#how-to-run-it), shown above | numbers per system call · command line options | |

**Done in part:** command line options (`--duration`, but no interval or output file), new scenarios (extra CPU load, but no bursts or several consumers) and application metrics (message latency, but no queue depth).

**Not done:** events when threads start and end, watching several processes at once, and log levels.

## The three questions

[Full answers](DETAILED_REPORT.md#questions), with the [tables of all runs](DETAILED_REPORT.md#results)

We used `run.sh` to run every workload with the observer on the consumer, and again on the producer. The data is in `results/`. The machine is a laptop with Ubuntu 24.04 in WSL2 (kernel 6.18, 20 CPUs), so the times will be different on the course VM.

| System calls per message, both sides | `shm` | `unix` | `net` | `iovec` |
| --- | ---: | ---: | ---: | ---: |
| market-data | 0.9 | 2.9 | 2.9 | - |
| cpu-intensive | 0.002 | 0.01 | 2.0 | - |
| io-intensive | **5.0** | 4.0 | 4.0 | **2.1** |

About 80 to 100 of the calls in each run only start the two programs. With the 100 messages of `market-data`, that adds almost 1 call per message.

### Which IPC mechanism makes the most system calls? Why?

* **Usually sockets.** The data goes through the kernel, so each message needs one `send` and one `recv`. TCP and UNIX sockets are the same here.
* **In `io-intensive`, shared memory.** The consumer is slow because it saves every message to the disk, so the buffer is always full. The producer sleeps until there is room, and the consumer wakes it up. Both are `futex` calls, about 3 for each message.
* **Batching helps the most.** `iovec` sends up to 64 messages with one call, so the producer needs 296 calls instead of 10,139. The `unix` variant of `cpu-intensive` also sends in batches.

### Why does the `shm` variant behave differently from the socket ones?

Both programs use the same piece of memory. Reading and writing it is a normal memory access, so the kernel does not carry the data and the observer sees no call. The kernel is needed only for waiting. This has two consequences:

* **Few calls do not mean little work.** The `cpu-intensive` consumer makes 43 calls in more than 70 seconds, but uses a full CPU.
* **The programs have to do the waiting themselves.** With sockets, `send` and `recv` wait inside the kernel. With shared memory, the programs use `futex` or check in a loop.

### How does the histogram change between `cpu-intensive` and `io-intensive`?

* **`cpu-intensive`: one group.** For TCP, 99.7% of the consumer's calls take less than 10us. The time is spent computing, between the calls.
* **`io-intensive`: a second group appears,** between 100us and 10 ms. These are about 10,000 calls, almost all of them `fsync`, one for each message. `fsync` waits for the disk, while `recv` and `write` only copy memory.

![Duration histograms for cpu-intensive](plots/histogram-cpu-intensive.png)

![Duration histograms for io-intensive](plots/histogram-io-intensive.png)

## Our own ideas

### 1. Spin instead of sleep

[Full section](DETAILED_REPORT.md#headline-change-wait-for-messages-by-spinning-instead-of-sleeping)

**What it does.** A consumer with nothing to read has to wait. Normally it sleeps until the kernel wakes it up, like waiting for the doorbell. We added a second way: it stays awake and keeps checking, like standing at the door.

| | `--wait=futex` (sleep) | `--wait=poll` (spin) |
| --- | --- | --- |
| While waiting | Asks the kernel to put it to sleep | Reads the message counter in a loop |
| A message arrives | The producer asks the kernel to wake the consumer, and a CPU has to switch to it | The consumer sees it at its next check. The kernel is not involved |

**How it works.** The two programs in `wait-modes/` share a ring buffer in memory. The producer writes the message first and only then increases the counter, so the consumer never sees half a message. No lock is needed, because each side changes only its own counter. The given workloads are not modified.

**How we measured.** The producer writes the time into each message, and the consumer compares it with its own clock when it sees the message. Producer and consumer have separate physical cores. The values are the median of 5 runs, without the observer.

| Latency | market-data, sleep | market-data, spin | cpu-intensive, sleep | cpu-intensive, spin |
| --- | ---: | ---: | ---: | ---: |
| p50 (typical) | 12.9us | **0.17us** | 47.7us | **0.19us** |
| p99 | 141us | **6.5us** | 175us | **8.6us** |
| p99.9 | 3,700us | **259us** | **342us** | 1,633us |
| CPU used | 1.7% | 100% | 63% | 100% |

![Latency of both wait modes](plots/wait-modes.png)

**What it shows.**

* **The wake-up is the expensive part.** The sleeping consumer goes to sleep and is woken up about 98,000 times for 100,000 messages. The spinning one sleeps once.
* **The price is a whole CPU core.** In `market-data`, the work itself needs only 1.7% of it.
* **The core must be free.** With another program on the same CPU, spinning is worse than sleeping: 51us against 2.7us.
* **It does not fix the slowest messages.** In `cpu-intensive`, p99.9 is worse with spinning. We think the virtual machine is the reason, but did not prove it.

Spin when every microsecond counts and there are cores to spare. Otherwise, sleep.

### 2. Live dashboard

[Full section](DETAILED_REPORT.md#bonus-live-dashboard)

**What it does.** The observer prints JSON, which is exact but hard to follow. The dashboard draws it while the programs run: system calls per second, their latency as a heat map, the message age and the thread states. Several runs can be shown next to each other.

![The dashboard replaying three recorded io-intensive runs](dashboard/screenshot.png)

**How it works.** It is a separate C++ program that reads the observer's output through a pipe. The observer itself is still only C, eBPF and `libbpf`. It also has its own build, so nobody needs graphics libraries to build the observer.

**What it shows.** The picture replays `io-intensive` with TCP, UNIX sockets and shared memory. With TCP, the messages get older every second. All three programs are blocked most of the time, and only shared memory uses `futex`.

**Cost.** It runs on its own CPU, but the consumer still needs about 4% more CPU time while the window is open (median of 10 runs). This is why every number in this report was measured without it.

### 3. Percentiles

[Full section](DETAILED_REPORT.md#bonus-latency-percentiles-per-system-call)

**What it does.** The list asks for numbers per system call. We went further, because an average hides the few slow calls, and those matter most in trading. For each system call, we report p50 (the typical call), p90, p99 (99% of the calls were at least this fast) and the maximum.

**How it works.** Storing every duration would cost too much. Instead, the kernel side keeps 140 counters for each system call, and each counter stands for a range of durations. A range is at most 25% wide, so a percentile can be at most 25% too high. Every CPU has its own counters, so no lock is needed. Once per second, the observer adds them up.

**Example.** One call type in one second of `io-intensive` with UNIX sockets:

```json
{"name":"fsync","count":1321,"p50_us":655.4,"p90_us":1048.6,"p99_us":1835.0,"max_us":10485.8}
```

![p50 and p99 of the main calls in io-intensive](plots/percentiles-io-intensive.png)

**What it shows.** A typical `fsync` takes about 0.7 ms, 250 times longer than a `write`. Receiving a message takes about 2us. A faster way to send messages would not help this program, because it is waiting for the disk.

**Cost.** About 6 ns per system call, which is within the noise of the measurement.

### 4. Start-up with and without cached files

[Full section](DETAILED_REPORT.md#bonus-start-up-with-and-without-cached-files)

**What it does.** Linux keeps files that were used recently in memory (the page cache). If a program is started when its files are not there yet, the disk has to deliver them first. Trading systems are started and prepared well before the market opens, so that no order pays for this. We measured how much time that preparation saves.

**How we measured.** `tools/warmup.sh` empties the page cache and starts the `market-data` TCP consumer with the observer attached. Then it starts it again, now with the files in memory. It does this 5 times, and these are the medians:

| | Files on the disk | Files in memory |
| --- | ---: | ---: |
| Starting the program (`execve`) | 2,097us | 262us |
| Time blocked in the whole run | 2,508us | 176us |
| Disk read requests | 79 | 0 |
| System calls | 142 | 142 |

**What it shows.**

* **The program does the same work, but starts 8 times slower.** The difference is the waiting for 79 disk reads. We can see this because the observer combines system calls, blocked time and disk requests.
* **It matters only at the start.** The messages that follow were not faster with the files in memory. This is a cost to pay before the market opens, not a way to make every message faster.

### 5. Sees programs other observers miss

Full sections: [`run.sh`](DETAILED_REPORT.md#changes-to-runsh), [PID namespaces](DETAILED_REPORT.md#design-notes)

* **Very short programs.** `market-data` ends after about 5 ms, before an observer can attach. `run.sh` now starts the program paused (`SIGSTOP`), attaches the observer and then lets it run (`SIGCONT`). We see it from its first system call.
* **WSL and containers.** There, a process has one number for you and another one for the kernel. The code we were given compared the two and never found the process. Our observer asks the kernel for the number as seen from your side (`bpf_get_ns_current_pid_tgid`). In our comparison, `bpftrace` had the same problem: filtering by process number found nothing.

## Bonuses from the list

### 6. Message age

[Full section](DETAILED_REPORT.md#bonus-message-age-tick-to-consumer)

**What it does.** It answers the question of a trader: how old is a price when my program gets it? A fast `recv` does not help if the message was already waiting for a long time.

**How it works.** The producers already write the time into each message. When `recv` returns, the observer reads that time from the program's memory and subtracts it from the current time. Both use the same clock, so the workloads are unchanged. It needs the position of the time inside the message, and `run.sh` passes it.

**Example.** The call takes 0.4us, but the message is 57us old:

```json
{"name":"recvfrom","count":101,"p50_us":0.4,"p90_us":0.5,"p99_us":41.0,"max_us":163.8},
{"name":"message_age","count":100,"p50_us":57.3,"p90_us":65.5,"p99_us":81.9,"max_us":114.7}
```

![Message age in io-intensive, second by second](plots/message-age-io-intensive.png)

**What it shows.** In `io-intensive`, the consumer is slow because it saves every message to the disk.

* **TCP: messages get up to 6.5 s old.** The large buffer takes all 10,000 messages at once, and they wait there.
* **UNIX sockets: about 0.1 s.** The small buffer fills up, so the producer has to wait and sends fresher messages.
* **A bigger buffer does not deliver prices sooner.** It only lets them get older.

**Check.** The consumer also logs the age itself. In all 6 runs, its oldest message falls into the same step as ours.

### 7. Comparison with strace, perf and bpftrace

[Full section](DETAILED_REPORT.md#bonus-comparison-with-strace-perf-and-bpftrace)

**What we did.** We gave four tools the same job: count and time every system call of one program. First in a loop of one very cheap call, to see the cost, and then with the same workload, to compare the counts.

![Time per call with each tool](plots/tool-cost.png)

| Tool | Added to each call | Calls counted in `io-intensive` | How it works |
| --- | ---: | ---: | --- |
| `bpftrace` | 178 ns | 30,107 | Counts inside the kernel, from a short script |
| **Our observer** | **210 ns** | **30,111** | Counts inside the kernel |
| `perf trace -s` | 6,166 ns | 30,001 | Sends every event out of the kernel |
| `strace -c` | 52,286 ns | 30,112 | Stops the program twice for every call |

**What it shows.**

* **Our counts are right.** The one call of difference to `strace` is a `recvfrom`. Each tool watched its own run, and TCP sometimes delivers a message in two parts.
* **We are about 250 times cheaper than `strace` and 29 times cheaper than `perf trace`.** `perf` also lost about 110 calls, because it could not keep up.
* **`bpftrace` is slightly cheaper.** It uses the same technology but does less at each call. Our script for it showed counts and times, but not the scheduler, memory, files or message age.
* **Our weak point:** programs that we do not watch also get about 0.1us slower per call, because our code has to check every call of the machine. For `perf` and `strace` this is almost zero.

### 8. Alerts and top N slowest calls

[Full section](DETAILED_REPORT.md#bonus-latency-alerts-through-a-ring-buffer)

**What it does.** With `--alert-us N`, every call slower than N microseconds is printed at once, with the reason. `--top N` adds a list of the N slowest calls to each second.

**How it works.** When a slow call ends, the kernel side puts a small record into a ring buffer, a queue between the kernel and our program. The observer sleeps until something arrives there. For each call, it also compares two counters from before and after: how long the thread waited for a CPU, and how often it went to sleep.

**Example.** This `write` normally takes about 20us. Here it took 7.9 ms:

```json
{"alert":"slow_syscall","timestamp":1797078590.512185,"tid":69600,"syscall":"write","duration_us":7901.9,"runnable_us":6565.2,"sleeps":0,"ret":52}
```

It never slept, and for 6.6 ms it was ready but had no CPU. So the disk is not the reason, the busy machine is.

**What it shows.** We ran `io-intensive` with UNIX sockets on an idle machine and next to two busy loops per CPU:

| Calls of 1 ms or more | Idle | Busy |
| --- | ---: | ---: |
| Alerts | 248 | 4,535 |
| Slowest `fsync` | 9.9 ms | 132 ms |

On the idle machine, almost all of them are `fsync` calls that wait for the disk. On the busy one, calls also lose time waiting for a CPU.

**Check.** The number of alerts is exactly the number of calls of 1 ms or more in the histogram, and no alert was lost.

**Stack of each slow call.** Each alert also carries a `stack` field: where in the program the slow call was made, as up to 16 user-space return addresses, innermost first. The kernel side gets them with `bpf_get_stack(..., BPF_F_USER_STACK)` while it fills the alert, so only slow calls pay for it. From an `io-intensive` `unix` run:

```json
{"alert":"slow_syscall",...,"syscall":"fsync","duration_us":1265.4,"runnable_us":0.0,"sleeps":2,"ret":0,"stack":["0x7556788a04c6","0x75567892c5a2","0x6464cf60cfa9","0x75567882a601","0x75567882a718","0x6464cf60c345"]}
```

All 91 alerts of that run had the same 6 frames. The `0x7556...` addresses are in the C library (the `fsync` wrapper, and the code that starts `main`). The `0x6464...` ones are in the consumer: the place in `main` that calls `fsync`, and `_start`. The observer prints raw addresses. Turning them into function names needs the process's memory map and `addr2line`, which we did not add. A program or library built without frame pointers can give fewer frames: on Ubuntu 24.04, the place in `main` is missing for `fsync`.

### 9. Running, blocked or waiting for a CPU

[Full section](DETAILED_REPORT.md#bonus-running-blocked-or-waiting-for-a-cpu)

**What it does.** It splits the time of a program into three parts:

* **Running:** it is on a CPU.
* **Blocked:** it sleeps until something happens, such as a message or the disk.
* **Waiting for a CPU:** it is ready, but every CPU is busy. This time is lost even if the program is perfect.

It also reports the CPU usage, the context switches (by itself or forced) and the moves between CPUs.

**How it works.** The kernel side runs when a thread gets a CPU, leaves it or is woken up (`sched_switch` and `sched_wakeup`). At each of these moments, it adds the time since the last one to the right part.

![Share of time running, blocked and waiting for a CPU](plots/thread-states.png)

**What it shows.**

* **`io-intensive` is limited by the disk.** Its consumers are blocked about 95% of the time. A faster CPU would not help.
* **Few system calls do not mean an idle program.** In `cpu-intensive`, the `shm` consumer makes 43 system calls in more than a minute, but uses 100% of a CPU.
* **Batching can cost time.** In `cpu-intensive`, UNIX sockets send everything at the end: 51 calls instead of 10,042. But the consumer sleeps for 7.9 s first, so the run takes 16.3 s instead of 9.0 s.

**Check.** Against the kernel's own counters, the number of switches matched exactly in four test programs. In one of them, we found that the kernel counts most of the wait after a wake-up as CPU time. Our observer shows it as waiting.

### 10. Reads and writes per file and socket

[Full section](DETAILED_REPORT.md#bonus-reads-and-writes-per-file-socket-and-pipe)

**What it does.** "10,066 `write` calls" does not say where the data went. With `--io`, the observer shows the calls, bytes, errors and time for each file, socket or pipe.

**How it works.** When a read or write starts, the kernel side looks up which file or socket the number in the call means. When it ends, it adds the bytes and the time there. The lookup is done at every call, because Linux gives the same number to another file after a `close`.

**Example.** The log file in one second of `io-intensive`:

```json
{"fd":4,"type":"file","name":"updates.log","write":{"calls":1450,"errors":0,"buffers":1450,"bytes":74599,"time_us":4623.6},"fsync":{"calls":1450,"errors":0,"time_us":991031.7}}
```

| Receiving 10,000 messages | Calls | Bytes | Time |
| --- | ---: | ---: | ---: |
| `net` | 10,003 | 270,000 | 14.0 ms |
| `iovec` | 161 | 270,000 | 1.8 ms |
| `shm` | 0 | 0 | 0 ms |

![Calls and time per resource in io-intensive](plots/io-per-resource.png)

**What it shows.** `iovec` gets the same data with 62 times fewer calls, because one call brings up to 64 messages. But over 99% of the read and write time goes into the `fsync` of one file, `updates.log`. That is the place to improve.

**Check.** A test program with a known number of reads and writes on files, a pipe and a socket: every count matched exactly.

### 11. Page faults and memory

[Full section](DETAILED_REPORT.md#bonus-page-faults-and-memory-in-use)

**What it does.** Shared memory needs no system calls, so a system call observer sees nothing. But the first time a program touches a page of memory (4 KB), the kernel has to connect it. We count and time these page faults, and report the memory in use: program files, its own data and shared memory.

**How it works.** The kernel side runs at the start and at the end of the kernel function that handles a page fault. A fault is *major* if the data had to come from the disk, otherwise *minor*. The memory is read once per second from the kernel's own counters, without `/proc`.

![Shared memory of the cpu-intensive shm consumer](plots/shared-memory-cpu-intensive.png)

**What it shows.**

* **We can see data arrive without any system call.** Each step in the chart is a new part of the queue that the consumer has reached.
* **Shared memory is cheap because the cost is paid once per page.** 50,000 messages needed only 4 page faults.
* **A fast program should touch its memory before it starts.** A fault takes about 1us, longer than the 0.17us for a message when spinning. Our own programs do this.

**Check.** A test program that touches a known number of pages: 25,002 minor faults against 25,000 in the kernel's counters, and 4,000 major faults in both.

### 12. Disk latency

[Full section](DETAILED_REPORT.md#bonus-disk-latency-block-io)

**What it does.** `fsync` is the slow call, but is the disk slow or the kernel around it? With `--blkio`, the observer measures how long the disk needs for each read, write and flush. A flush makes the disk really store what it has only in its own cache.

**How it works.** The kernel side runs when a request goes to the disk and when the disk says it is done. It measures all disks of the machine, because the kernel often sends the requests from its own threads and not from the program.

**What it shows.** In `io-intensive`, per `fsync`:

| | Requests | Typical time of each |
| --- | ---: | ---: |
| Disk writes | 3 | 41us |
| Flushes | 2 | 197us |

* **Together this is about 520us of the 655us** of a typical `fsync`. So most of the time is the disk.
* **The slow ones are slow flushes.** Whenever an `fsync` took about 10 ms, a flush took about 10 ms in the same second.
* **Saving 51 bytes costs 16 KB on the disk,** because the file system also writes its journal.

### 13. Cost of the observer

[Full section](DETAILED_REPORT.md#bonus-cost-of-the-observer)

**What we measured.** A program that makes one very cheap call millions of times, with and without the observer. For the other parts, we did the same with context switches, page faults and reads.

| Added to | Cost for the program we watch | Cost for other programs |
| --- | ---: | ---: |
| Each system call | about 0.2us | about 0.1us |
| Each context switch | 0.14us | 0.1us |
| Each page fault | 0.14us | 0.07us |
| Each read or write, with `--io` | another 0.22us | not measured |

**What it shows.** For `io-intensive`, with about 4,000 calls per second, this is about 0.1% of one CPU. A program that makes a million calls per second would lose about 20%. The most expensive option, `--io`, is therefore off by default.

### 14. Plotting script

[Full section](DETAILED_REPORT.md#bonus-plotting-script)

`tools/plot_results.py` reads the recorded data in `results/` and draws every chart of this report, except the picture of the dashboard. After a new run, the charts can be updated with one command.

## How we used AI

We used an LLM, Claude (through Claude Code), for most of this project: it wrote most of the code and the scripts, and the text of both reports and of our part of the README. Commits made with it carry a `Co-Authored-By: Claude` line.

**How we worked with it:**

1. **We chose what to build.** We went through the list of bonuses, picked the ones that say something about trading systems, and added ideas of our own, such as spinning against sleeping. We divided the features between the two of us.
2. **One feature at a time.** For each one, we first agreed on a short plan: which events in the kernel, which data to keep, and what it would cost. Then Claude wrote the code.
3. **We ran it.** Loading programs into the kernel needs root, so we ran the tests ourselves on our machines, and looked at the results before the code was added.
4. **We asked for explanations.** After a feature worked, we had Claude explain it in simple words, with the important lines of the code.

**We did not trust a result only because it looked right.** An LLM can write code that runs but counts the wrong thing. So the numbers were checked against something independent:

| What | Checked against |
| --- | --- |
| Number of system calls | `strace -c` |
| Context switches, CPU time, page faults, memory | The kernel's own counters, with small test programs |
| Reads and writes per file | A program with a known number of calls and bytes |
| Message age | The consumer's own log |
| Alerts | The number of slow calls in the histogram |

**These checks found real mistakes.** Some examples:

* Our first "without the observer" times for `--io` were twice as high as they should be. The observer of the previous test was still stopping. We measured them again.
* The plan for `--io` was to look up a file only the first time. Linux reuses file numbers, so this would have mixed two files. It now looks up the file at every call.
* An early version lost 48 of 100 message ages, because the kernel could not reserve memory at that moment. The memory is now reserved at the start.
* Some numbers in the text did not match the data files. We recalculated them from `results/`.

Where we only have a guess for the reason of a result, the reports say so.
