#!/usr/bin/env bash
set -euo pipefail

AXON=/Users/wagueacarine/axon
cd "$AXON"

"$AXON/tests/host_check.sh"
"$AXON/scripts/rebuild-qemu.sh"

"$AXON/vm/run-vm.sh" &
VM_PID=$!
cleanup() {
	"$AXON/vm/stop-vm.sh" 2>/dev/null || true
	kill "$VM_PID" 2>/dev/null || true
	wait "$VM_PID" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

for _ in $(seq 1 90); do
	if "$AXON/vm/ssh.sh" true >/dev/null 2>&1; then
		break
	fi
	sleep 2
done
"$AXON/vm/ssh.sh" true

SCP_OPTS=(-P 2222 -i ~/.ssh/id_ed25519_axon
	-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null)
"$AXON/vm/ssh.sh" 'mkdir -p /tmp/axon'
scp "${SCP_OPTS[@]}" -r "$AXON/kernel" "$AXON/sdk" "$AXON/examples" "$AXON/bench" \
	axon@127.0.0.1:/tmp/axon/
"$AXON/vm/ssh.sh" '
	set -e
	cd /tmp/axon/kernel
	make clean
	make
	sudo rmmod axon 2>/dev/null || true
	sudo insmod axon.ko
	sudo dmesg | grep -q "AXON selftests VADD/COPY/DOT/MATMUL/ASYNC OK"
	cd /tmp/axon/sdk
	make clean
	make test
	sudo ./axon_sdk_test /dev/axon0
	cd /tmp/axon/examples
	make clean
	make
	sudo ./ops_userspace /dev/axon0
	sudo ./vadd_userspace /dev/axon0
	sudo ./async_userspace /dev/axon0
	cd /tmp/axon/bench
	make clean
	make
	sudo ./axon_bench /dev/axon0 1024 100
	sudo ./axon_bench /dev/axon0 1024 100 8
	sudo rmmod axon
'
