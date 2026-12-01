#!/usr/bin/env bash
set -euo pipefail
AXON=/Users/wagueacarine/axon
BUILD="$AXON/vendor/qemu/build"
BIN="$BUILD/qemu-system-aarch64-unsigned"

cp "$AXON/qemu-device/axon-pci.c" "$AXON/vendor/qemu/hw/misc/axon-pci.c"
ninja -C "$BUILD" qemu-system-aarch64
codesign --force --sign - --entitlements "$AXON/qemu-device/hvf.entitlements" "$BIN"
codesign -d --entitlements - "$BIN"
