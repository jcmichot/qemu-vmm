# 0.12-beta validation

The starting tree matched the QEMU-VMM 0.11-beta manifest at
`c63c35c7a0524f2b106ceed382e1fc45192620ae`. The updated cumulative
patch was reapplied with zero fuzz to the reconstructed upstream files.
All 42 affected files matched the distribution byte for byte.

## Test environment

Clang 19 cross builds on Linux used separate FreeBSD 14.5 and 15.2 amd64
base sysroots, the base libusb and libvmmapi, and matching ports library
versions. Build flags included --enable-bhyve, --enable-libusb, --enable-vnc
and --enable-tcg. The lab used -O0 and unstripped binaries. The distribution
build script defaults to -O2. A native FreeBSD compilation at -O2 remains
to be checked.

Each binary ran inside its own FreeBSD GENERIC release under an outer
software-emulated AMD SVM machine (TCG, two virtual CPUs, 1360 MiB).
The inner machine ran QEMU-VMM with -accel bhyve and one vCPU.
No qemu_accel.ko was loaded. The hashes of the stock vmm.ko files matched
before and after each run. Logs below contain the test sections of the
serial transcripts with load addresses suppressed.

| Checks | 14.5 | 15.2 |
| --- | --- | --- |
| Launcher, device list, reset with and without USB, ambiguous selector, rejection of unreserved GPU | [Pass](validation/14.5-guest.log) | [Pass](validation/15.2-guest.log) |
| Unique VID/PID and rejection of an address with incorrect VID/PID | [Pass](validation/14.5-unique.log) | [Pass](validation/15.2-unique.log) |
| Dual USB enumeration and keyboard input | [Pass](validation/14.5-key.log) | [Pass](validation/15.2-key.log) |

## Reproducing the input check

Use an isolated FreeBSD test VM with nested SVM or VMX, a separate serial
console and synthetic USB devices only. Add these options to the outer QEMU
command line before launching FreeBSD.

```sh
-device qemu-xhci,id=outer -device usb-kbd,bus=outer.0 -device usb-mouse,bus=outer.0
```

Inside FreeBSD, check that usbconfig shows a QEMU keyboard and mouse as
ugen0.2 and ugen0.3. Both have ID 0627:0001. Load the stock vmm module.
From the unpacked and compiled distribution run
`sh tests/usb-lab.sh --synthetic-only`. The test can wait up to 45 seconds
for the inner guest. Send `sendkey k 110` repeatedly from the outer HMP
monitor after USB_LAB_START. The inner guest has no console input channel
for the synthetic key other than its USB keyboard. The BIOS initializes both
devices and the boot sector prints W, waits for k via INT 16h, then prints
K and powers off. The test checks WK, BIOS keyboard initialization and exit.
SeaBIOS emitted wrmsr_smp resource warnings in both runs. The input and
shutdown checks completed despite these warnings.

Rebuild the tiny test disk using GNU binutils on Linux if needed.

```sh
as --32 tests/usb-key.S -o /tmp/key.o
ld -m elf_i386 -Ttext 0x7c00 --oformat binary /tmp/key.o -o /tmp/usb-key.raw
truncate -s 1M /tmp/usb-key.raw
cmp /tmp/usb-key.raw tests/usb-key.raw
```

## Remaining hardware checks

No physical UPS, YubiKey, GPU or Intel N97 was attached. The tests do not
establish UPS telemetry, YubiKey OTP, FIDO or CCID operation, automatic
host driver recovery, GPU DMA, interrupt delivery or rendering. The GPU
negative test used an absent PCI function. Never assign the N97 host
display. The installer and network test suites were not rerun here.
