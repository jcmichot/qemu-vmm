# Detached VM management over SSH

The optional manager is based on the original September 2024 Orange Pi
[launcher](https://blog.michot.fr/2024/09/). It keeps the serial
terminal, guest agent, monitor and VM process separate. It does not
replace the original foreground `vm.sh` interface.

## Requirements

A working QEMU-VMM installation on FreeBSD amd64, Python 3.8 or newer,
and an interactive SSH terminal. On the host, as root:

```sh
pkg install -y python312 xorriso mtools
kldstat -m vmm >/dev/null 2>&1 || kldload vmm
```

The manager selects `python3` or a versioned Python 3 interpreter.
No additional kernel module is required. `QEMU_ACCEL=no` is the default.
Neither VNC nor socat is required.

## Per-VM configuration

From the project directory:

```sh
install -d -m 700 /usr/local/etc/qemu-vmm /qemu
test -e /usr/local/etc/qemu-vmm/freebsd.conf || \
    install -m 600 examples/freebsd-serial.conf /usr/local/etc/qemu-vmm/freebsd.conf
test -e /qemu/freebsd.raw || truncate -s 32G /qemu/freebsd.raw
vi /usr/local/etc/qemu-vmm/freebsd.conf
```

For the Intel N97 host with bridge0 and a dedicated tap0:

```sh
NAME=freebsd
ARCH=amd64
ACCEL=bhyve
CPUS=4
MEMORY=2048
DISK1=/qemu/freebsd.raw
TAPS="tap0@02:00:00:00:00:01"
UEFI_VARS=/qemu/freebsd-vars.fd
FREEBSD_ISO=/qemu/freebsd-serial.iso
INSTALL_ATTACH=yes
GUEST_AGENT=yes
QEMU_ACCEL=no
```

The existing TAP must be up, have MTU 1500 and be a member of the
appropriate bridge. The manager does not change host networking.
See the main README for bridge setup. Use a different TAP and fixed
MAC address per NIC and per VM, including VMs on different hosts on the same LAN. Change the sample MAC addresses before reusing a configuration on another host. Up to four raw disks are supported via
DISK1 through DISK4; additional devices are never inferred from host
disk names. Do not reuse writable images or EFI variable files between
simultaneously running VMs. The configuration is trusted shell code:
keep it root-owned and mode 0600 when running as root.

## FreeBSD installation

On the host, copy a checksum-verified official amd64 ISO to
`/qemu/freebsd.iso`. Prepare a separate serial ISO:

```sh
sh freebsd-serial-iso.sh /qemu/freebsd.iso /qemu/freebsd-serial.iso
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/freebsd.conf freebsdinstall
```

The VM starts in a separate session, and the installer command attaches
the serial terminal. If a screen was printed before attachment,
press Enter or Ctrl-L. Select vt100 if prompted. During installation,
use the writable VirtIO disk, not the installation medium.

Before finishing the installer, use the final shell of the installed
system, not the host shell:

```sh
sysrc -f /boot/loader.conf comconsole_speed=115200 console=comconsole
grep '^ttyu0' /etc/ttys
```

Ensure ttyu0 is enabled (on or onifconsole). Exit the shell and shut down
the guest at the end of installation. The installation launch requests
no automatic QEMU reboot; verify its state with `status` and shut the
guest down from its console if necessary. Then start without the ISO:

```sh
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/freebsd.conf start
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/freebsd.conf console
```

## Debian 13 installation

Use a separate disk, EFI variable file and TAP (for example tap1, already
attached to bridge0). Create the second configuration:

```sh
test -e /usr/local/etc/qemu-vmm/debian.conf || \
    install -m 600 examples/debian-serial.conf /usr/local/etc/qemu-vmm/debian.conf
test -e /qemu/debian.raw || truncate -s 32G /qemu/debian.raw
vi /usr/local/etc/qemu-vmm/debian.conf
```

Set at least:

```sh
NAME=debian
ARCH=amd64
ACCEL=bhyve
CPUS=4
MEMORY=2048
DISK1=/qemu/debian.raw
TAPS="tap1@02:00:00:00:00:02"
UEFI_VARS=/qemu/debian-vars.fd
FREEBSD_ISO=
DEBIAN_INSTALLER=/qemu/debian-serial.raw
INSTALL_ATTACH=yes
GUEST_AGENT=yes
QEMU_ACCEL=no
```

The bundled preparation helper downloads and checks the Debian 13
netboot kernel and initrd and generates a FAT installer. The VM needs
working network access to the Debian mirror.

```sh
sh debian-serial-efi.sh /qemu/debian-serial.raw
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/debian.conf debianinstall
```

The installer image is read-only and appears before the target disk
(usually /dev/vda is the installer and /dev/vdb is the writable disk).
Choose the target by its capacity. From the EFI shell, if startup.nsh
does not run automatically, enter the installer filesystem (normally
`fs0:`) and execute `startup.nsh`. This is a netboot installer, not a
Debian ISO.

Before reboot, in the installed Debian system, ensure GRUB includes
`console=ttyS0,115200n8` in the kernel command line in
`/etc/default/grub`. Then run `update-grub` and enable
`serial-getty@ttyS0.service`. On ARM64 use ttyAMA0 instead.
Shut down the guest and start using the same configuration. The
`start` action omits the installer disk and ISO, even if configured.

```sh
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/debian.conf start
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/debian.conf console
```

## Daily operation

For any guest, use the corresponding configuration with these actions:

| Action | Description |
| --- | --- |
| start | Detached normal boot, no installation media |
| freebsdinstall | Serial FreeBSD ISO boot; attach unless INSTALL_ATTACH=no |
| debianinstall | Serial Debian EFI FAT installer; attach unless INSTALL_ATTACH=no |
| console | Attach the serial console; Ctrl-O detaches, Ctrl-C reaches the guest |
| status | Inspect QMP state and PID |
| stop | Request a graceful shutdown using QGA, or the virtual power button |
| force-stop | Explicit QMP quit; equivalent to cutting power |
| debug | Attach the separate human QEMU monitor (Ctrl-O detaches) |
| log | Last 100 lines of host QEMU diagnostic log |
| seriallog | Last 100 lines of the serial log |

Runtime sockets and logs normally reside in `/var/run/qemu-vmm/NAME/`,
mode 0700. Logs grow until rotated or removed while the VM is stopped.
Use `RUNTIME_ROOT=/var/log/qemu-vmm` if persistence across host reboot
is required (ensure the parent directory is private).
A single console attachment is allowed at a time. QMP state and
lifecycle locks prevent accidentally starting the same guest twice.
If the VM is unresponsive, inspect logs and its process rather than
deleting a running guest's sockets or PID file. Closing SSH only
disconnects the terminal, not the QEMU process.

## Guest agent

Install the guest agent inside the operating system, not on the host.

On Debian:

```sh
apt install qemu-guest-agent
systemctl enable --now qemu-guest-agent
```

On FreeBSD, install the `qemu-guest-agent` package and follow its
package message for the rc.d service and serial transport settings.
The virtual port is `org.qemu.guest_agent.0`.

Without a responsive agent, the manager sends QMP system_powerdown.
A successful request is not confirmation of shutdown. If the guest
does not power off, use the guest console and its normal shutdown
command. The forced action is separate and never runs automatically.

## ARM64 compatibility boundary

The manager can select AArch64 `virt`, Cortex-A57 and MMIO VirtIO devices
when supplied with a working qemu-system-aarch64 binary and a matching
AAVMF code and variables template. Set:

```sh
ARCH=arm64
ACCEL=tcg
QEMU_BIN=/usr/local/bin/qemu-system-aarch64
FIRMWARE_CODE=/qemu/AAVMF_CODE.fd
FIRMWARE_TEMPLATE=/qemu/AAVMF_VARS.fd
UEFI_VARS=/qemu/arm64-vars.fd
```

The helpers accept `--arch arm64` to select the UEFI-only FreeBSD ISO
layout or the Debian arm64 netboot files and PL011 console.
These ARM64 preparation paths were added but are not yet validated
against official installer ISO images. ARM64 hardware acceleration in
QEMU-VMM is not included in this launcher update; the manager explicitly
rejects ARM64 bhyve rather than silently falling back to TCG.
AMD64 VT-x/SVM, its existing USB/GPU options, and stock vmm.ko stay
unchanged. No ARMv7 work is included.

## Regression tests

```sh
sh tests/launcher.sh
sh tests/manager-args.sh
QEMU_BIN=/path/to/qemu-system-x86_64 python3 tests/manager.py
# Optional, only on a native or nested FreeBSD host with stock VMM loaded:
TEST_ACCEL=bhyve QEMU_BIN=/path/to/qemu-system-x86_64 python3 tests/manager.py
```

See [validation results](SERIAL-VALIDATION.md) for the actual test boundary.
The first two use argument-capture stubs without opening host devices.
The last test uses a real QEMU TCG guest, a disposable serial echo boot
sector and a pseudo-terminal to check two attachment cycles, Ctrl-C,
Ctrl-O, duplicate-start rejection and explicit power-off.
