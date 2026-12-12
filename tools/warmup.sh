#!/bin/bash
# Cold start against warm start: runs the market-data net consumer under the
# observer right after the page cache was emptied (cold), then once more
# (warm), ROUNDS times. Needs root and a build of //...
# Usage: sudo tools/warmup.sh [ROUNDS]
# Output: results/warmup/{cold,warm}-N.json

set -euo pipefail

rounds=${1:-5}
root=$(cd "$(dirname "$0")/.." && pwd)
bin=$root/bazel-bin
out=$root/results/warmup
log=$(mktemp)
mkdir -p "$out"

# Same start as run.sh: the consumer waits, paused, until the observer is ready.
observe() {
	local producer consumer observer

	"$bin/market-data/md-net-producer" >/dev/null &
	producer=$!
	sleep 0.5
	bash -c 'kill -STOP $$; exec "$0"' "$bin/market-data/md-net-consumer" >/dev/null &
	consumer=$!
	"$bin/observer/observer" --blkio "$consumer" net >"$1" 2>"$log" &
	observer=$!
	until grep -q "^Watching PID" "$log"; do sleep 0.1; done
	kill -CONT "$consumer"
	wait "$producer" "$consumer" "$observer" # the observer stops by itself
}

# The workload opens its input file relative to its directory.
cd "$root/market-data/net-sock"
for round in $(seq "$rounds"); do
	# Write dirty pages, then drop the page cache: the next run has to read
	# its program, its libraries and its input file from the disk.
	sync
	echo 3 >/proc/sys/vm/drop_caches
	observe "$out/cold-$round.json"
	observe "$out/warm-$round.json"
done
rm -f "$log"
echo "Results: $out"
