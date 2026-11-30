#!/usr/bin/env bash
set -euo pipefail
PIDFILE=/Users/wagueacarine/axon/vm/vm.pid
if [ -f "$PIDFILE" ]; then kill "$(cat "$PIDFILE")" 2>/dev/null || true; rm -f "$PIDFILE"; fi
