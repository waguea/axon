#!/usr/bin/env bash
set -euo pipefail
PIDFILE=/Users/wagueacarine/axon/vm/vm.pid
if [ -f "$PIDFILE" ]; then
	PID=$(cat "$PIDFILE")
	if ps -p "$PID" -o comm= 2>/dev/null | grep -q 'qemu-system-aarch64'; then
		kill "$PID" 2>/dev/null || true
	fi
	rm -f "$PIDFILE"
fi
