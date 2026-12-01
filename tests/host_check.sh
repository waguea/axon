#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

cleanup() {
	make -C sdk clean >/dev/null 2>&1 || true
	make -C bench clean >/dev/null 2>&1 || true
}
trap cleanup EXIT

git diff --check

test -f qemu-device/axon-pci.c
test -f kernel/axon_main.c
test -f kernel/axon_uapi.h
test -f sdk/axon.c
test -f examples/Makefile
test -f examples/async_userspace.c
test -f spec/axon-hw-interface.md

test -x scripts/rebuild-qemu.sh
test -x scripts/run-e2e.sh
test -x vm/run-vm.sh
test -x vm/ssh.sh
test -x vm/stop-vm.sh
test -x tests/host_check.sh

bash -n scripts/rebuild-qemu.sh
bash -n scripts/run-e2e.sh
bash -n vm/run-vm.sh
bash -n vm/ssh.sh
bash -n vm/stop-vm.sh
bash -n tests/host_check.sh

grep -q 'AXON_OP_MATMUL' qemu-device/axon-pci.c
grep -q 'AXON_IOCTL_EXEC' kernel/axon_uapi.h
grep -q 'AXON_IOCTL_GET_INFO' kernel/axon_main.c
grep -q 'axon_matmul' sdk/axon.c
grep -q 'axon_submit' sdk/axon.c
grep -q 'AXON_IOCTL_SUBMIT' kernel/axon_uapi.h
grep -q 'AXON_REG_CQ_TAIL' kernel/axon.h
grep -q 'axon_bench' bench/Makefile
grep -q 'axon_uapi.h' examples/ops_userspace.c
grep -q 'async_userspace' examples/Makefile

make -C sdk clean all
make -C bench clean all
make -n -C examples >/dev/null

echo "AXON host source checks OK"
