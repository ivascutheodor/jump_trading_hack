#!/bin/bash
# Repeats the comparison of the two wait modes without the observer, and then
# 3 times with a busy program on the consumer's CPU. No root; takes 5 minutes.
# Output: output/wait-modes-repeated.json (one JSON object per run)

set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
out=$root/output/wait-modes-repeated.json
mkdir -p "$root/output"
bin=$root/bazel-bin/wait-modes
consumer_cpu=2
producer_cpu=4

cd "$root"
bazel build //wait-modes:all
cd wait-modes # the producer opens its input file relative to this directory
: >"$out"

compare() { # work, shares its CPU (true or false)
	local mode latencies

	for mode in futex poll; do
		taskset -c $producer_cpu "$bin/wait-producer" --work="$1" --wait=$mode >/dev/null &
		producer=$!
		sleep 0.3
		latencies=$(taskset -c $consumer_cpu "$bin/wait-consumer" --work="$1" --wait=$mode)
		wait "$producer"
		echo "{\"work\":\"$1\",\"wait\":\"$mode\",\"shared_cpu\":$2,${latencies#\{}" | tee -a "$out"
	done
}

for _ in 1 2 3 4 5; do
	compare market-data false
	compare cpu-intensive false
done

taskset -c $consumer_cpu bash -c 'while :; do :; done' &
busy=$!
trap 'kill $busy' EXIT
for _ in 1 2 3; do
	compare market-data true
done
