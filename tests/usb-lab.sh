#!/bin/sh
# Run only inside an isolated FreeBSD test VM with synthetic USB devices.
# Attach a QEMU keyboard and mouse to the outer xHCI, in that order.
set -eu
[ "${1:-}" = --synthetic-only ] || exit 2
cd "$(dirname "$0")/.."
usbconfig list | grep '^ugen0.2: <QEMU USB Keyboard'
usbconfig list | grep '^ugen0.3: <QEMU USB Mouse'
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp tests/usb-key.raw "$work/key.raw"
chmod u+w "$work/key.raw"
export QEMU_BHYVE_RESET=1
usb=usb-host,bus=xhci.0,strict-match=on,vendorid=0x0627,productid=1,hostbus=0
echo 'USB_LAB_START'
rc=0
timeout -k 5 45 ./build/qemu-system-x86_64 -L sources/qemu-11.1.4/pc-bios \
    -nodefaults -machine pc,hpet=off -accel bhyve -cpu qemu64 \
    -global bhyve-apic.vapic=off -m 256 -bios firmware/bios-up.bin \
    -serial stdio -monitor none -display none -nic none \
    -chardev "file,id=dbg,path=$work/bios.log" \
    -device isa-debugcon,iobase=0x402,chardev=dbg \
    -drive "file=$work/key.raw,id=d,format=raw,if=none" \
    -device virtio-blk-pci,drive=d -device qemu-xhci,id=xhci \
    -device "$usb,hostaddr=2" -device "$usb,hostaddr=3" >"$work/serial" || rc=$?
cat "$work/serial"
echo
grep -Ei 'USB|xhci|fail|warn' "$work/bios.log" || :
test "$rc" = 0
grep -q 'USB keyboard initialized' "$work/bios.log"
grep -q WK "$work/serial"
echo 'USB_KEY_OK'
