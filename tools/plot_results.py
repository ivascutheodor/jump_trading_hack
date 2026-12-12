#!/usr/bin/env python3
"""Draw the charts used in REPORT.md from results/*.json.

Needs matplotlib. Usage: python3 tools/plot_results.py
"""

import json
import math
import statistics
from pathlib import Path
from statistics import median

import matplotlib

matplotlib.use("Agg")  # Write image files, no window needed.
import matplotlib.pyplot as plt
from matplotlib.ticker import FuncFormatter, MaxNLocator, NullLocator

ROOT = Path(__file__).resolve().parent.parent
RESULTS = ROOT / "results"
AGE_RESULTS = RESULTS / "message-age"  # extra run.sh runs for message age
PLOTS = ROOT / "plots"

VARIANTS = {
    "market-data": ["shm", "unix", "net"],
    "cpu-intensive": ["shm", "unix", "net"],
    "io-intensive": ["shm", "unix", "net", "iovec"],
}
ROLES = ["consumer", "producer"]
BUCKETS = ["<10us", "<100us", "<1ms", "<10ms", "≥10ms"]

# The calls that io-intensive makes for every message (or batch).
MAIN_CALLS = {
    ("shm", "consumer"): ["write", "fsync", "futex"],
    ("shm", "producer"): ["futex"],
    ("unix", "consumer"): ["recvfrom", "write", "fsync"],
    ("net", "consumer"): ["recvfrom", "write", "fsync"],
    ("iovec", "consumer"): ["readv", "write", "fsync"],
}

ROLE_COLORS = {"consumer": "#257de0", "producer": "#f47230"}
IPC_NAMES = {"unix": "UNIX socket", "net": "TCP"}
IPC_COLORS = {"unix": "#257de0", "net": "#f47230"}
# Time running, blocked and waiting for a CPU.
STATES = {
    "running": ("running_us", "#257de0"),
    "blocked": ("blocked_us", "#d5d5d5"),
    "waiting for a CPU": ("runnable_us", "#ec4647"),
}
WAIT_MODES = {"futex": ("sleep (futex)", "#257de0"), "poll": ("spin (poll)", "#f47230")}
PERCENTILE_COLORS = {"p50": "#00b894", "p99": "#6a4ce2"}
TEXT, MUTED, GRID = "#191919", "#666666", "#e4e4e4"

plt.rcParams.update({
    "font.size": 10,
    "text.color": TEXT,
    "axes.labelcolor": MUTED,
    "axes.edgecolor": GRID,
    "axes.axisbelow": True,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "xtick.color": MUTED,
    "ytick.color": MUTED,
    "grid.color": GRID,
    "grid.linewidth": 0.8,
})


def load_samples(workload, ipc, role):
    """Return one dictionary per second of the run."""
    path = RESULTS / f"{workload}-{ipc}-{role}.json"
    return [json.loads(line) for line in path.read_text().splitlines()]


def total_histogram(samples):
    """Add up the duration histograms of all seconds."""
    histograms = [sample["syscall_duration_histogram"] for sample in samples]
    return [sum(bucket) for bucket in zip(*histograms)]


def median_percentile(samples, call, field):
    """Return the median of a per-second percentile of one system call."""
    return median(entry[field] for sample in samples
                  for entry in sample["syscalls"] if entry["name"] == call)


def message_ages(samples):
    """Return the message_age entry of every second that received messages."""
    return [entry for sample in samples for entry in sample["syscalls"]
            if entry["name"] == "message_age"]


def load_age_runs(workload, ipc):
    """Return the samples of every extra message age run, in run order."""
    paths = sorted(AGE_RESULTS.glob(f"{workload}-{ipc}-*.json"),
                   key=lambda path: int(path.stem.rsplit("-", 1)[1]))
    return [[json.loads(line) for line in path.read_text().splitlines()]
            for path in paths]


def own_p50_per_second(samples, latencies_ns):
    """Median of the latencies the consumer logged itself, for each second.

    The consumer logs its messages in order, so the observer's count for each
    second says which lines of the log belong to that second.
    """
    medians = []
    start = 0
    for age in message_ages(samples):
        second = sorted(latencies_ns[start:start + age["count"]])
        medians.append(second[len(second) // 2] / 1e6)
        start += age["count"]
    return medians


def short_number(count):
    """Keep the labels of neighbouring bars apart: 18,499 becomes 18.5k."""
    return f"{round(count / 1000, 1):g}k" if count >= 1000 else str(count)


def format_time(microseconds):
    """Return a short text such as 3.9 ms or 8.2 s."""
    if microseconds < 1e6:
        return f"{microseconds / 1e3:.1f} ms"
    return f"{microseconds / 1e6:.1f} s"


def save(figure, name):
    PLOTS.mkdir(exist_ok=True)
    figure.savefig(PLOTS / name, dpi=160, facecolor="white")
    plt.close(figure)
    print(f"Wrote plots/{name}")


def plot_histograms(workload):
    """One panel per IPC variant, consumer and producer side by side."""
    variants = VARIANTS[workload]
    figure, panels = plt.subplots(1, len(variants), sharey=True, squeeze=False,
                                  figsize=(3.6 * len(variants), 3.8),
                                  layout="constrained")
    width = 0.38
    highest = 0
    for panel, ipc in zip(panels[0], variants):
        for side, role in zip((-1, 1), ROLES):
            counts = total_histogram(load_samples(workload, ipc, role))
            highest = max(highest, *counts)
            positions = [bucket + side * (width / 2 + 0.02)
                         for bucket in range(len(BUCKETS))]
            # Start at 0.5 so that a single call is still a visible bar: a
            # logarithmic axis has no zero. Empty buckets get no bar.
            heights = [max(count - 0.5, 0) for count in counts]
            panel.bar(positions, heights, width, bottom=0.5,
                      color=ROLE_COLORS[role], label=role)
            for position, count in zip(positions, counts):
                if count:
                    panel.annotate(short_number(count), (position, count), (0, 3),
                                   textcoords="offset points", ha="center",
                                   fontsize=7, color=MUTED)
        panel.set_title(ipc, fontsize=11)
        panel.set_xticks(range(len(BUCKETS)), BUCKETS, fontsize=8.5)
        panel.tick_params(length=0)
        panel.grid(axis="y")

    first = panels[0][0]
    first.set_yscale("log")
    first.set_ylim(0.5, highest * 2.5)
    first.yaxis.set_major_formatter(FuncFormatter(lambda y, _: f"{y:,.0f}"))
    first.yaxis.set_minor_locator(NullLocator())
    first.set_ylabel("system calls (log scale)")
    figure.suptitle(f"{workload}: how long the system calls took", fontsize=13)
    figure.legend(*first.get_legend_handles_labels(), ncols=2, frameon=False,
                  loc="outside lower center")
    save(figure, f"histogram-{workload}.png")


def plot_percentiles():
    """p50 and p99 of the main calls in io-intensive, one row per call."""
    figure, axis = plt.subplots(figsize=(9, 5.6), layout="constrained")
    labels = []
    row = 0
    ticks = []
    for (ipc, role), calls in MAIN_CALLS.items():
        samples = load_samples("io-intensive", ipc, role)
        for call in calls:
            p50 = median_percentile(samples, call, "p50_us")
            p99 = median_percentile(samples, call, "p99_us")
            axis.plot([p50, p99], [row, row], color="#c9c9c9", linewidth=2,
                      zorder=1)
            for value, name, offset, align in ((p50, "p50", -8, "right"),
                                               (p99, "p99", 8, "left")):
                axis.scatter(value, row, s=60, zorder=2,
                             color=PERCENTILE_COLORS[name],
                             label=name if not ticks else None)
                axis.annotate(f"{value:,.1f}", (value, row), (offset, 0),
                              textcoords="offset points", ha=align,
                              va="center", fontsize=8, color=MUTED)
            ticks.append(row)
            labels.append(f"{ipc} {role}: {call}")
            row += 1
        row += 0.6  # Space between programs.

    axis.set_yticks(ticks, labels, color=TEXT)
    axis.invert_yaxis()
    axis.set_xscale("log")
    axis.set_xlim(0.5, 5000)
    axis.xaxis.set_major_formatter(FuncFormatter(lambda x, _: f"{x:,.0f}"))
    axis.xaxis.set_minor_locator(NullLocator())
    axis.set_xlabel("duration in microseconds (log scale)")
    axis.tick_params(length=0)
    axis.grid(axis="x")
    figure.suptitle("io-intensive: typical (p50) and slow (p99) duration "
                    "of each call", fontsize=13)
    figure.legend(ncols=2, frameon=False, loc="outside lower center")
    save(figure, "percentiles-io-intensive.png")


def plot_thread_states():
    """Share of each run spent running, blocked and waiting for a CPU."""
    figure, axis = plt.subplots(figsize=(9, 6.4), layout="constrained")
    ticks, labels = [], []
    row = 0
    for workload, variants in VARIANTS.items():
        for ipc in variants:
            for role in ROLES:
                samples = load_samples(workload, ipc, role)
                times = [sum(sample["scheduler"][field] for sample in samples)
                         for field, _ in STATES.values()]
                left = 0
                for (name, (_, color)), time in zip(STATES.items(), times):
                    share = 100 * time / sum(times)
                    axis.barh(row, share, 0.72, left=left, color=color,
                              label=name if not ticks else None)
                    left += share
                axis.annotate(format_time(sum(times)), (100, row), (6, 0),
                              textcoords="offset points", va="center",
                              fontsize=8, color=MUTED)
                ticks.append(row)
                labels.append(f"{workload} {ipc} {role}")
                row += 1
        row += 0.6  # Space between workloads.

    axis.set_yticks(ticks, labels, color=TEXT, fontsize=9)
    axis.invert_yaxis()
    axis.set_xlim(0, 100)
    axis.set_xlabel("% of the run (total time on the right)")
    axis.tick_params(length=0)
    axis.grid(axis="x")
    figure.suptitle("Where the time goes", fontsize=13)
    figure.legend(ncols=3, frameon=False, loc="outside lower center")
    save(figure, "thread-states.png")


def plot_cpu_over_time():
    """CPU usage of both sides of cpu-intensive, second by second.

    run.sh observes one side at a time, so the two lines are separate runs.
    """
    figure, panels = plt.subplots(1, 2, sharey=True, figsize=(10, 3.6),
                                  layout="constrained")
    for panel, ipc in zip(panels, ("net", "unix")):
        for role in ROLES:
            usage = [sample["scheduler"]["cpu_percent"]
                     for sample in load_samples("cpu-intensive", ipc, role)]
            panel.plot(range(1, len(usage) + 1), usage, marker="o",
                       markersize=5, linewidth=2, color=ROLE_COLORS[role],
                       label=role)
        panel.set_title(ipc, fontsize=11)
        panel.set_xlabel("second of the run")
        panel.set_ylim(0, 108)
        panel.xaxis.set_major_locator(MaxNLocator(integer=True))
        panel.tick_params(length=0)
        panel.grid(axis="y")
    panels[0].set_ylabel("CPU usage (%)")
    figure.suptitle("cpu-intensive: CPU usage in each second", fontsize=13)
    figure.legend(*panels[0].get_legend_handles_labels(), ncols=2,
                  frameon=False, loc="outside lower center")
    save(figure, "cpu-usage-cpu-intensive.png")


def plot_age_market_data():
    """p50 and maximum message age of every market-data run, fastest first."""
    figure, panels = plt.subplots(1, 2, sharex=True, figsize=(10, 4.6),
                                  layout="constrained")
    for panel, ipc in zip(panels, IPC_NAMES):
        ages = [(run, message_ages(samples)[0])  # 100 messages fit in 1 second
                for run, samples in enumerate(load_age_runs("market-data", ipc), 1)]
        ages.sort(key=lambda item: (item[1]["p50_us"], item[1]["max_us"]))
        for row, (_, age) in enumerate(ages):
            p50, oldest = age["p50_us"], age["max_us"]
            panel.plot([p50, oldest], [row, row], color="#c9c9c9", linewidth=2,
                       zorder=1)
            # When both values are equal, the p50 dot covers the other one.
            for value, name in ((oldest, "p99"), (p50, "p50")):
                panel.scatter(value, row, s=60, zorder=2,
                              color=PERCENTILE_COLORS[name])
            text = f"{p50:.0f}" if p50 == oldest else f"{p50:.0f} to {oldest:.0f}"
            panel.annotate(text, (oldest, row), (8, 0),
                           textcoords="offset points", va="center",
                           fontsize=8, color=MUTED)
        panel.set_yticks(range(len(ages)), [f"run {run}" for run, _ in ages],
                         color=TEXT)
        panel.invert_yaxis()
        panel.set_title(IPC_NAMES[ipc], fontsize=11)
        panel.set_xlim(0, 400)
        panel.set_xlabel("age in microseconds")
        panel.tick_params(length=0)
        panel.grid(axis="x")
    handles = [plt.Line2D([], [], linestyle="", marker="o", markersize=7.5,
                          color=PERCENTILE_COLORS[name]) for name in ("p50", "p99")]
    figure.legend(handles, ["typical message (p50)", "oldest message"], ncols=2,
                  frameon=False, loc="outside lower center")
    figure.suptitle("market-data: how old a message is when it arrives",
                    fontsize=13)
    save(figure, "message-age-market-data.png")


def bucket_range(top_us):
    """Return both ends, in seconds, of the histogram bucket ending at top_us."""
    top_ns = top_us * 1000
    width_ns = 2 ** (int(math.log2(top_ns - 100)) - 2)  # 4 per power of two
    return (top_ns - width_ns) / 1e9, top_ns / 1e9


def plot_age_io():
    """Message age in io-intensive: the observer against the consumer's log."""
    figure, axis = plt.subplots(figsize=(9, 4.6), layout="constrained")
    for ipc, name in IPC_NAMES.items():
        color = IPC_COLORS[ipc]
        for run, samples in enumerate(load_age_runs("io-intensive", ipc), 1):
            latency_file = (AGE_RESULTS /
                            f"io-intensive-{ipc}-{run}-consumer-latency-ns.txt")
            latencies = [int(value) for value in latency_file.read_text().split()]
            own = [p50 / 1000 for p50 in own_p50_per_second(samples, latencies)]
            seconds = range(1, len(own) + 1)
            axis.plot(seconds, own, color=color, linewidth=2, marker="o",
                      markersize=5, zorder=3)
            if run > 1:
                continue  # the buckets of the other runs are nearly the same
            for second, age in zip(seconds, message_ages(samples)):
                low, high = bucket_range(age["p50_us"])
                axis.bar(second, high - low, 0.3, bottom=low, color=color,
                         alpha=0.3, zorder=2)
        axis.annotate(f"{name}: {own[-1]:.1f} s", (seconds[-1], own[-1]),
                      (16, 0), textcoords="offset points", va="center")

    axis.set_xlim(0.6, 8)
    axis.set_xticks(range(1, 8))
    axis.set_ylim(0, 7)
    axis.set_xlabel("second of the run")
    axis.set_ylabel("typical age (p50) in seconds")
    axis.tick_params(length=0)
    axis.grid(axis="y")
    handles = [plt.Rectangle((0, 0), 1, 1, color=MUTED, alpha=0.3),
               plt.Line2D([], [], color=MUTED, linewidth=2, marker="o",
                          markersize=5)]
    figure.legend(handles, ["observer (histogram bucket of the p50)",
                            "consumer's own log, 3 runs"],
                  ncols=2, frameon=False, loc="outside lower center")
    figure.suptitle("io-intensive: how old the messages are when they arrive",
                    fontsize=13)
    save(figure, "message-age-io-intensive.png")


def load_wait_runs(work, mode, shared_cpu):
    """Return the repeated runs of one wait mode, without the observer."""
    lines = (RESULTS / "wait-modes-repeated.json").read_text().splitlines()
    runs = [json.loads(line) for line in lines]
    return [run for run in runs if (run["work"], run["wait"], run["shared_cpu"])
            == (work, mode, shared_cpu)]


def plot_wait_modes():
    """Message latency of both wait modes: median of the runs, and their range."""
    cases = {
        "market-data": ("market-data", False),
        "cpu-intensive": ("cpu-intensive", False),
        "market-data on a busy CPU": ("market-data", True),
    }
    fields = {"p50_ns": "p50", "p90_ns": "p90", "p99_ns": "p99", "p999_ns": "p99.9"}
    figure, panels = plt.subplots(1, len(cases), sharey=True, figsize=(11, 4.2),
                                  layout="constrained")
    for panel, (title, (work, shared_cpu)) in zip(panels, cases.items()):
        for side, (mode, (name, color)) in zip((-1, 1), WAIT_MODES.items()):
            runs = load_wait_runs(work, mode, shared_cpu)
            for position, field in enumerate(fields):
                values = [run[field] / 1000 for run in runs]
                x = position + side * 0.16
                panel.plot([x, x], [min(values), max(values)], color=color,
                           alpha=0.35, linewidth=5, solid_capstyle="round")
                panel.scatter(x, median(values), s=60, zorder=2, color=color,
                              label=name if position == 0 else None)
                panel.annotate(f"{median(values):.2g}" if median(values) < 10
                               else f"{median(values):,.0f}",
                               (x, max(values)), (0, 7), ha="center",
                               textcoords="offset points", fontsize=8, color=MUTED)
        panel.set_title(title, fontsize=10.5)
        panel.set_xticks(range(len(fields)), fields.values())
        panel.tick_params(length=0)
        panel.grid(axis="y")
    first = panels[0]
    first.set_yscale("log")
    first.set_ylim(0.1, 50000)
    first.yaxis.set_major_formatter(FuncFormatter(lambda y, _: f"{y:,g}"))
    first.yaxis.set_minor_locator(NullLocator())
    first.set_ylabel("latency in microseconds (log scale)")
    figure.legend(*first.get_legend_handles_labels(), ncols=2, frameon=False,
                  loc="outside lower center")
    figure.suptitle("From writing a message to seeing it: sleep or spin", fontsize=13)
    save(figure, "wait-modes.png")


def plot_shared_memory():
    """The cpu-intensive shm consumer reaches new messages page by page."""
    lines = (RESULTS / "memory" / "cpu-intensive-shm-consumer.json").read_text()
    samples = [json.loads(line) for line in lines.splitlines()]
    samples = samples[:-1]  # the program gives the memory back as it ends
    shared = [sample["memory"]["shared_kb"] for sample in samples]
    seconds = range(1, len(samples) + 1)

    figure, axis = plt.subplots(figsize=(9, 3.8), layout="constrained")
    axis.step(seconds, shared, where="post", color=ROLE_COLORS["consumer"],
              linewidth=2, label="shared memory in use")
    grown = [(second, size) for second, size, before
             in zip(seconds, shared, [0] + shared) if size > before]
    axis.scatter(*zip(*grown), s=60, zorder=2, color=ROLE_COLORS["producer"],
                 label="page fault that made new messages visible")
    for second, size in grown:
        axis.annotate(f"{size} KB", (second, size), (0, 8), ha="center",
                      textcoords="offset points", fontsize=9, color=MUTED)
    axis.set_xlim(0, len(samples) + 1)
    axis.set_ylim(0, 240)
    axis.set_xlabel("second of the run")
    axis.set_ylabel("KB")
    axis.tick_params(length=0)
    axis.grid(axis="y")
    figure.legend(ncols=2, frameon=False, loc="outside lower center")
    figure.suptitle("cpu-intensive shm consumer: 50,000 messages, no system calls",
                    fontsize=13)
    save(figure, "shared-memory-cpu-intensive.png")


def total_io(ipc, types, operation, field):
    """Add up one --io counter of the io-intensive consumer over its run."""
    path = RESULTS / "io" / f"io-intensive-{ipc}-consumer.json"
    samples = [json.loads(line) for line in path.read_text().splitlines()]
    return sum(resource[operation][field] for sample in samples
               for resource in sample["io"]
               if resource["type"] in types and operation in resource
               and resource.get("name") != "libc.so.6")


def plot_io():
    """Calls and time of io-intensive, split by what they were used for."""
    sockets = ("unix_socket", "inet_socket")
    uses = {
        "read from the socket": (sockets, "read", "#257de0"),
        "write to updates.log": (("file",), "write", "#f47230"),
        "fsync of updates.log": (("file",), "fsync", "#6a4ce2"),
    }
    variants = VARIANTS["io-intensive"]
    figure, panels = plt.subplots(1, 2, sharey=True, figsize=(11, 4.4),
                                  layout="constrained")
    for panel, field, title, scale in zip(
            panels, ("calls", "time_us"), ("number of calls", "time in milliseconds"),
            (1, 1000)):
        for row, ipc in enumerate(variants):
            for offset, (name, (types, operation, color)) in enumerate(uses.items()):
                value = total_io(ipc, types, operation, field) / scale
                position = row + (offset - 1) * 0.26
                if value:
                    panel.barh(position, value, 0.22, color=color)
                panel.annotate(f"{value:,.0f}" if value >= 10 or not value
                               else f"{value:.1f}", (max(value, 1), position),
                               (5, 0), textcoords="offset points", va="center",
                               fontsize=8, color=MUTED)
        panel.set_xscale("log")
        panel.set_xlim(1, 40000)
        panel.set_title(f"{title} (log scale)", fontsize=11)
        panel.xaxis.set_major_formatter(FuncFormatter(lambda x, _: f"{x:,.0f}"))
        panel.xaxis.set_minor_locator(NullLocator())
        panel.tick_params(length=0)
        panel.grid(axis="x")
    panels[0].set_yticks(range(len(variants)), variants, color=TEXT)
    panels[0].invert_yaxis()
    handles = [plt.Rectangle((0, 0), 1, 1, color=color)
               for _, _, color in uses.values()]
    figure.legend(handles, uses, ncols=3, frameon=False, loc="outside lower center")
    figure.suptitle("io-intensive consumer: 10,000 messages", fontsize=13)
    save(figure, "io-per-resource.png")


def plot_tool_cost():
    """Time per getppid call with each tracing tool attached."""
    times = {}
    for line in (RESULTS / "compare" / "cost.txt").read_text().splitlines():
        tool, call, watched, *values = line.split()
        if call == "getppid" and watched == "self":
            times.setdefault(tool, []).extend(map(float, values))
    names = {"none": "no tool", "bpftrace": "bpftrace", "observer": "our observer",
             "perf": "perf trace -s", "strace": "strace -c"}
    figure, panel = plt.subplots(figsize=(9, 3.2), layout="constrained")
    for row, tool in enumerate(names):
        value = statistics.median(times[tool])
        panel.barh(row, value, 0.55,
                   color="#257de0" if tool == "observer" else "#9aa3ad")
        panel.annotate(f"{value:,.0f} ns", (value, row), (6, 0),
                       textcoords="offset points", va="center", color=MUTED)
    panel.set_yticks(range(len(names)), names.values(), color=TEXT)
    panel.invert_yaxis()
    panel.set_xscale("log")
    panel.set_xlim(10, 200000)
    panel.xaxis.set_major_formatter(FuncFormatter(lambda x, _: f"{x:,.0f}"))
    panel.xaxis.set_minor_locator(NullLocator())
    panel.tick_params(length=0)
    panel.grid(axis="x")
    panel.set_title("Time per getppid call, in nanoseconds (log scale)", fontsize=12)
    save(figure, "tool-cost.png")


def main():
    for workload in VARIANTS:
        plot_histograms(workload)
    plot_percentiles()
    plot_thread_states()
    plot_cpu_over_time()
    plot_age_market_data()
    plot_age_io()
    plot_wait_modes()
    plot_shared_memory()
    plot_io()
    plot_tool_cost()


if __name__ == "__main__":
    main()
