#!/usr/bin/env python3
"""Draw the charts used in REPORT.md from results/*.json.

Needs matplotlib. Usage: python3 tools/plot_results.py
"""

import json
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
IPC_COLORS = {"unix": "#257de0", "net": "#f47230"}
# Time running, blocked and waiting for a CPU.
STATES = {
    "running": ("running_us", "#257de0"),
    "blocked": ("blocked_us", "#d5d5d5"),
    "waiting for a CPU": ("runnable_us", "#ec4647"),
}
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
    return f"{count / 1000:.3g}k" if count >= 1000 else str(count)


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
    """p50 and maximum message age of every market-data run."""
    figure, axis = plt.subplots(figsize=(9, 4.2), layout="constrained")
    for side, ipc in zip((-1, 1), IPC_COLORS):
        for run, samples in enumerate(load_age_runs("market-data", ipc), 1):
            age = message_ages(samples)[0]  # 100 messages fit in one second
            x = run + side * 0.17
            axis.plot([x, x], [age["p50_us"], age["max_us"]], linewidth=2,
                      color=IPC_COLORS[ipc], alpha=0.45, zorder=1)
            axis.scatter(x, age["p50_us"], s=45, color=IPC_COLORS[ipc],
                         label=ipc if run == 1 else None, zorder=2)

    axis.set_xticks(range(1, 11))
    axis.set_xlabel("run")
    axis.set_ylim(0, None)
    axis.set_ylabel("age in microseconds")
    axis.tick_params(length=0)
    axis.grid(axis="y")
    figure.suptitle("market-data: age of the messages when the consumer "
                    "receives them\n(dot: p50, line: up to the maximum)",
                    fontsize=12)
    figure.legend(ncols=2, frameon=False, loc="outside lower center")
    save(figure, "message-age-market-data.png")


def plot_age_io():
    """Per-second p50 of the message age in io-intensive, against the time
    the consumer measured itself."""
    figure, panels = plt.subplots(1, 2, figsize=(10, 4.2),
                                  layout="constrained")
    for panel, ipc in zip(panels, IPC_COLORS):
        runs = load_age_runs("io-intensive", ipc)
        for run, samples in enumerate(runs, 1):
            latency_file = (AGE_RESULTS /
                            f"io-intensive-{ipc}-{run}-consumer-latency-ns.txt")
            latencies = [int(value) for value in latency_file.read_text().split()]
            observer = [age["p50_us"] / 1000 for age in message_ages(samples)]
            own = own_p50_per_second(samples, latencies)
            seconds = range(1, len(observer) + 1)
            panel.plot(seconds, observer, marker="o", color=IPC_COLORS[ipc],
                       label="observer" if run == 1 else None)
            panel.scatter(seconds, own, s=60, facecolors="none",
                          edgecolors=TEXT, zorder=3,
                          label="consumer's own clock" if run == 1 else None)
        panel.set_title(f"{ipc} ({len(runs)} runs)", fontsize=11)
        panel.set_xlabel("second of the run")
        panel.set_ylim(0, panel.get_ylim()[1] * 1.05)
        panel.tick_params(length=0)
        panel.grid(axis="y")
        panel.legend(frameon=False, loc="lower right")
    panels[0].set_ylabel("p50 age in milliseconds")
    figure.suptitle("io-intensive: age of the messages received in each second",
                    fontsize=12)
    save(figure, "message-age-io-intensive.png")


def main():
    for workload in VARIANTS:
        plot_histograms(workload)
    plot_percentiles()
    plot_thread_states()
    plot_cpu_over_time()
    plot_age_market_data()
    plot_age_io()


if __name__ == "__main__":
    main()
