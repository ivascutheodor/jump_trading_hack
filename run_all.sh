#!/bin/bash
# Compiles everything, runs every workload with the observer and checks that
# each run recorded data. Asks for the sudo password; takes about 5 minutes.
# Usage:  ./run_all.sh
# Output: output/ (results/ holds the submitted data and is never changed)

set -uo pipefail

cd "$(dirname "$0")" || exit 1
export OUTPUT_DIR=$PWD/output
failed=0
errors=$(mktemp)
trap 'rm -f "$errors"' EXIT

# Print how many system calls a file has, and look for the given texts in it.
check() { # name, file, texts...
	local name=$1 file=$2 calls text

	shift 2
	calls=$(grep -o '"syscall_count":[0-9]*' "$file" 2>/dev/null |
		awk -F: '{ total += $2 } END { print total + 0 }')
	for text in "$@"; do
		grep -qF "$text" "$file" 2>/dev/null || { echo "  missing: $text"; calls=0; }
	done
	if [ "${calls:-0}" -gt 0 ]; then
		printf 'ok      %-45s %s system calls\n' "$name" "$calls"
	else
		printf 'FAILED  %s\n' "$name"
		failed=1
	fi
}

run() { # workload, ipc, role
	rm -f "$OUTPUT_DIR/$1-$2-$3.json"
	./run.sh "$1" "$2" "$3" >/dev/null 2>"$errors" || cat "$errors"
	check "$1 $2 $3" "$OUTPUT_DIR/$1-$2-$3.json" '"scheduler":' '"syscalls":'
}

echo "Compiling"
bazel build //... || exit 1
sudo -v || exit 1 # ask for the password now

for ipc in shm unix net shm-futex shm-poll; do
	run market-data $ipc consumer
done
for ipc in unix net iovec shm; do
	run io-intensive $ipc consumer
done
run io-intensive net producer
for ipc in unix net shm; do
	run cpu-intensive $ipc consumer
done

echo "Every option of the observer in one run"
OUTPUT_DIR=$OUTPUT_DIR/all-options \
	OBSERVER_OPTIONS="--io --blkio --alert-us 200 --top 5" \
	./run.sh io-intensive unix >/dev/null 2>"$errors" || cat "$errors"
check "all options" "$OUTPUT_DIR/all-options/io-intensive-unix-consumer.json" \
	'"name":"updates.log"' '"blkio":' '"alert":"slow_syscall"' '"slowest":[{' \
	'"stack":["0x' '"name":"message_age"'

echo "Start-up with and without cached files"
sudo env OUTPUT_DIR="$OUTPUT_DIR" tools/warmup.sh 1 >/dev/null
check "without cached files" "$OUTPUT_DIR/warmup/cold-1.json" '"blkio":'
check "with cached files" "$OUTPUT_DIR/warmup/warm-1.json" '"blkio":'

[ $failed = 0 ] || { echo "Something failed, see above"; exit 1; }
echo "ALL OK: the data is in $OUTPUT_DIR"
