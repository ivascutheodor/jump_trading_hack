#!/bin/bash
# Live demo: runs the workloads in a loop with the observer on the consumer, and
# shows the observer's output in the dashboard. Close the window to stop.
#
# Usage: ./dashboard/live.sh [workload-ipc ...]
#            default: io-intensive-net io-intensive-unix market-data-shm-futex market-data-shm-poll
#        ./dashboard/live.sh --replay [results/FILE.json ...]
#            plays recorded results instead; needs no root

set -euo pipefail

runs=(io-intensive-net io-intensive-unix market-data-shm-futex market-data-shm-poll)
root=$(cd "$(dirname "$0")/.." && pwd)
dashboard_bin=$root/dashboard/bazel-bin/dashboard

# WSL only: after Ubuntu was stopped and started again, its windows can stay
# invisible until WSL itself restarts.
if grep -qs "rdp_allocate_shared_memory: Failed" /mnt/wslg/weston.log; then
	echo "Linux windows are invisible right now. Run 'wsl --shutdown' in PowerShell and try again." >&2
	exit 1
fi

# The dashboard is a Bazel module of its own, so the observer builds without it.
(cd "$root/dashboard" && bazel build //:dashboard)

if [ "${1:-}" = --replay ]; then
	shift
	[ $# -gt 0 ] || set -- "${runs[@]/#/$root/results/}"
	files=()
	for file in "$@"; do
		[ -f "$file" ] || file=$file-consumer.json
		files+=("$file")
	done
	exec "$dashboard_bin" "${files[@]}"
fi
[ $# -eq 0 ] || runs=("$@")

sudo=sudo
[ "$(id -u)" -eq 0 ] && sudo=
# Ask for the password now: the observer runs in the background.
[ -z "$sudo" ] || sudo -v

cd "$root"
bazel build //... >/dev/null
bin=$root/bazel-bin
observer_bin=$bin/observer/observer

# Keep the dashboard and the observer away from the CPUs of the workload.
# Machines with few CPUs run without pinning.
on_consumer= on_producer= on_observer= on_dashboard=
if [ "$(nproc)" -ge 8 ]; then
	on_consumer="taskset -c 2"
	on_producer="taskset -c 4"
	on_observer="taskset -c 6"
	on_dashboard="taskset -c 7-$(($(nproc) - 1))"
fi

work=$(mktemp -d)
mkfifo "$work/lines"
consumer=
producer=
dashboard=

stop_run() {
	# The observer runs as root, so stop it directly instead of its sudo.
	[ -z "$consumer" ] || $sudo pkill -f "^$observer_bin $consumer( |\$)" || true
	kill $producer $consumer 2>/dev/null || true
	kill -CONT $consumer 2>/dev/null || true
	consumer=
	producer=
}
cleanup() {
	trap - EXIT INT TERM
	stop_run
	[ -z "$dashboard" ] || kill "$dashboard" 2>/dev/null || true
	rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 0' INT TERM

window_open() { kill -0 "$dashboard" 2>/dev/null; }

run() {
	local workload ipc prefix dir programs options=() layout= observer

	[[ $1 =~ ^([a-z]+-[a-z]+)-(.+)$ ]] || { echo "Unknown workload: $1" >&2; exit 1; }
	workload=${BASH_REMATCH[1]} ipc=${BASH_REMATCH[2]}

	case $workload in
	market-data) prefix=md ;;
	cpu-intensive) prefix=cpuint ;;
	io-intensive) prefix=io ;;
	*) echo "Unknown workload: $1" >&2; exit 1 ;;
	esac
	programs=$workload/$prefix-$ipc
	dir=$workload/
	case $ipc in
	shm) dir+=shm ;;
	unix) dir+=unix-sock ;;
	net) dir+=net-sock ;;
	iovec) dir+=net-sock-iovec programs=$workload/net-iovec ;;
	shm-futex | shm-poll)
		dir=wait-modes
		programs=wait-modes/wait
		options=("--work=$workload" "--wait=${ipc#shm-}")
		;;
	*) echo "Unknown IPC variant: $1" >&2; exit 1 ;;
	esac
	# These consumers receive timestamped messages, so also measure their age.
	if [ "$workload" != cpu-intensive ]; then
		case $ipc in
		unix | net) layout=$ipc ;;
		esac
	fi

	echo "Running $1"
	# Workloads open their input files relative to the variant directory.
	cd "$root/$dir"
	$on_producer "$bin/$programs-producer" "${options[@]}" >/dev/null 3>&- &
	producer=$!
	sleep 0.5

	# The consumer starts paused, until the observer is attached.
	$on_consumer bash -c 'kill -STOP $$; exec "$@"' bash "$bin/$programs-consumer" "${options[@]}" >/dev/null 3>&- &
	consumer=$!
	echo "{\"label\":\"$1-consumer\"}" >&3
	: >"$work/log"
	$sudo $on_observer "$observer_bin" "$consumer" $layout >&3 2>"$work/log" 3>&- &
	observer=$!
	until grep -q "^Watching PID" "$work/log"; do
		# Not kill -0: it fails for a process of root, even if it is alive.
		if ! ps -p "$observer" >/dev/null; then
			cat "$work/log" >&2
			exit 1
		fi
		sleep 0.1
	done
	kill -CONT "$consumer"

	while window_open && kill -0 "$consumer" 2>/dev/null; do sleep 0.2; done
	sleep 1.2 # let the observer emit the last interval
	stop_run
}

exec 3<>"$work/lines"
$on_dashboard "$dashboard_bin" <"$work/lines" 3>&- &
dashboard=$!

while window_open; do
	for variant in "${runs[@]}"; do
		window_open || break
		run "$variant"
	done
done
echo "The dashboard window was closed."
