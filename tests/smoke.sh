#!/bin/sh
# Non-destructive build check. No guest or kernel module is started.
set -eu
cd "$(dirname "$0")/.."
q=./build/qemu-system-x86_64
"$q" --version | grep -F '11.1.4'
"$q" -accel help | grep -w bhyve
"$q" -device help | grep -F virtio-net-pci
test -s firmware/bios.bin
test -s firmware/bios-up.bin
"$q" -device usb-host,help 2>&1 | grep -F strict-match
"$q" -device help | grep -F qemu-xhci
"$q" -device help | grep -F vmm-gpu
