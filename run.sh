#!/bin/bash
# Usage: ./run.sh <workload> <ipc> [role]
#   workload: market-data | cpu-intensive | io-intensive
#   ipc:      shm | unix | net | iovec (vectored TCP, io-intensive only)
#   role:     consumer (default) | producer
# Output:     results/<workload>-<ipc>-<role>.json (one JSON object per line)

set -euo pipefail

usage() {
	echo "Usage: $0 <market-data|cpu-intensive|io-intensive> <shm|unix|net|iovec> [consumer|producer]" >&2
	exit 1
}

[ $# -ge 2 ] || usage
workload=$1
ipc=$2
role=${3:-consumer}

case $workload in
market-data) prefix=md ;;
cpu-intensive) prefix=cpuint ;;
io-intensive) prefix=io ;;
*) usage ;;
esac

name=$prefix-$ipc
case $ipc in
shm) dir=shm ;;
unix) dir=unix-sock ;;
net) dir=net-sock ;;
iovec)
	[ "$workload" = io-intensive ] || usage
	dir=net-sock-iovec
	name=net-iovec
	;;
*) usage ;;
esac

case $role in
consumer | producer) ;;
*) usage ;;
esac

# Socket consumers receive timestamped messages, so also measure their age.
# cpu-intensive messages carry no timestamp.
layout=
if [ "$role" = consumer ] && [ "$workload" != cpu-intensive ]; then
	case $ipc in
	unix | net) layout=$ipc ;;
	esac
fi

sudo=sudo
[ "$(id -u)" -eq 0 ] && sudo=
# Ask for the password now: the observer runs in the background.
[ -z "$sudo" ] || sudo -v

root=$(cd "$(dirname "$0")" && pwd)
cd "$root"
bazel build //... >/dev/null

bin=$root/bazel-bin
out=$root/results/$workload-$ipc-$role.json
log=$(mktemp)
mkdir -p "$root/results"

pids=()
target=
cleanup() {
	kill "${pids[@]}" 2>/dev/null || true
	kill -CONT "${pids[@]}" 2>/dev/null || true
	# The observer runs as root, so stop it directly instead of its sudo.
	[ -z "$target" ] ||
		$sudo pkill -f "^$bin/observer/observer $target( |\$)" || true
	wait 2>/dev/null || true
	rm -f "$log"
}
trap cleanup EXIT

# Start the producer or the consumer. The observed one starts paused, so that
# the observer is attached before its first system call.
start() {
	local program=$bin/$workload/$name-$1

	if [ "$1" != "$role" ]; then
		"$program" >/dev/null &
		pids+=("$!")
		return
	fi

	bash -c 'kill -STOP $$; exec "$0"' "$program" >/dev/null &
	target=$!
	pids+=("$target")
	$sudo "$bin/observer/observer" "$target" $layout >"$out" 2>"$log" &
	observer=$!

	until grep -q "^Watching PID" "$log"; do
		if ! ps -p "$observer" >/dev/null; then
			cat "$log" >&2
			exit 1
		fi
		sleep 0.1
	done
	kill -CONT "$target"
}

# Workloads open their input files relative to the variant directory.
cd "$root/$workload/$dir"

start producer
sleep 0.5
start consumer

wait "${pids[@]}" || true
# Let the observer emit the last interval.
sleep 1.5

echo "Observer output: $out ($(wc -l <"$out") samples)"
