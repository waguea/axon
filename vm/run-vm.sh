#!/usr/bin/env bash
set -euo pipefail
AXON=/Users/wagueacarine/axon
QEMU="$AXON/vendor/qemu/build/qemu-system-aarch64-unsigned"
QIMG="$AXON/vendor/qemu/build/qemu-img"
BIOS="$AXON/vendor/qemu/build/pc-bios/edk2-aarch64-code.fd"
DISK="$AXON/vm/axon.qcow2"
SEED="$AXON/vm/seed.iso"
VARS="$AXON/vm/edk2-aarch64-vars.fd"
LOG="$AXON/vm/vm.log"
PID="$AXON/vm/vm.pid"

if [ ! -f "$VARS" ]; then
  dd if=/dev/zero of="$VARS" bs=1m count=64 status=none
  # copy VARS template if present, else zeroed is fine for cloud boot
  if [ -f "$AXON/vendor/qemu/build/pc-bios/edk2-arm-vars.fd" ]; then
    cp "$AXON/vendor/qemu/build/pc-bios/edk2-arm-vars.fd" "$VARS"
  fi
fi

exec "$QEMU" \
  -name axon-dev \
  -pidfile "$PID" \
  -machine virt,gic-version=3,highmem=on \
  -accel hvf -cpu host \
  -smp 4 -m 6G \
  -nographic \
  -drive if=pflash,format=raw,readonly=on,file="$BIOS" \
  -drive if=pflash,format=raw,file="$VARS" \
  -drive if=virtio,format=qcow2,file="$DISK" \
  -drive if=virtio,format=raw,readonly=on,file="$SEED" \
  -device virtio-net-pci,netdev=n0 \
  -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22 \
  -serial mon:stdio \
  -device axon-pci \
  "$@"
