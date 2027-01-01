# QEMU-VMM

[Experimental UEFI and secondary GPU assignment](docs/GPU.md)

![QEMU-VMM](docs/logo.png)

QEMU-VMM adds a FreeBSD accelerator to QEMU 11.1.4 for amd64 hosts.
Select `-accel bhyve` to execute guest CPUs through FreeBSD's
`libvmmapi` and the stock `vmm.ko`. QEMU provides the machine model,
firmware interface, disks and networking. The bhyve executable is only
needed for independent comparisons.

This beta targets test systems. Use disposable disks for initial trials.
The default launcher requires no extra kernel module.

## Why QEMU-VMM when FreeBSD already has bhyve?

The goal is not to replace bhyve or to develop another hypervisor from
scratch. FreeBSD already has a mature native virtualization stack, and
bhyve remains an excellent choice for running conventional FreeBSD and
Linux virtual machines.

QEMU-VMM offers a different userspace virtualization stack on top of the
**same FreeBSD VMM kernel infrastructure**. Guest CPUs execute through
`vmm.ko` and `libvmmapi`, while QEMU provides the virtual machine model,
device emulation, storage, networking and management interfaces.
This brings the QEMU ecosystem to a FreeBSD host without requiring a
Linux/KVM host or replacing FreeBSD's virtualization kernel module.

| Aspect | Why use QEMU-VMM? |
| --- | --- |
| Familiar environment | Reuse QEMU command-line conventions, guest configurations and operational knowledge acquired on Linux/KVM or other QEMU platforms. Host-specific options and devices still need adapting. |
| Virtual hardware | Benefit from QEMU's extensive device model, including VirtIO, different emulated controllers and firmware options. This provides a path to supporting a broader range of guest configurations. |
| Storage | QEMU's block layer and tools such as `qemu-img` provide a common approach to disk images, conversion and, where supported, backing files and snapshots. The supplied launcher currently uses raw disks. |
| USB peripherals | Forward an individual USB device, such as a UPS or YubiKey, without dedicating an entire physical USB controller to the guest. Hardware testing is still required. |
| Automation | Use QEMU's standard QMP and HMP monitor interfaces, guest agent, Unix-socket serial console and existing automation conventions. The supplied serial manager supports detached operation over SSH without requiring VNC. |
| Development and portability | Retain QEMU's TCG emulation as a separate execution mode for testing and architectures that cannot be accelerated by the host. Native ARM64 VMM support is a development objective, alongside continued AMD64 support. |

This distinction matters particularly when migrating existing QEMU/KVM
workloads to FreeBSD, maintaining heterogeneous Linux and FreeBSD hosts,
or requiring virtual hardware or management interfaces from the QEMU
ecosystem. It does not imply that KVM command lines, VM state, management
tools or live-migration streams can be transferred unchanged.

### Design principles

- Keep FreeBSD's original `vmm.ko` unmodified and use the native VMM API.
- Keep additional kernel acceleration modules strictly optional.
- Preserve the choice between the QEMU userspace stack and native bhyve.
- Measure performance against bhyve on the same hardware and under the
  same workload, rather than assuming either implementation is faster.
- Clearly separate implemented and tested functionality from experimental
  features and upstream QEMU capabilities that still need validation.

QEMU's larger device and management stack can also introduce additional
CPU overhead and complexity. For a straightforward VM that needs none of
these capabilities, native bhyve may be the simpler and more efficient
choice. QEMU-VMM exists to offer an alternative, not to make bhyve obsolete.

See the [FreeBSD virtualization handbook](https://docs.freebsd.org/en/books/handbook/virtualization/),
the [QEMU system emulation introduction](https://www.qemu.org/docs/master/system/introduction.html),
and the [USB emulation documentation](https://www.qemu.org/docs/master/system/devices/usb.html)
for the underlying technologies.

## Compatibility

| Component | Evidence |
| --- | --- |
| FreeBSD 14.5 and 15.2 amd64 | Base source cross-built and tested at -O0 on each release with stock VMM. This release additionally passed a FreeBSD 15.2 -O2 cross-build and nested reset/console tests. The maintainer confirmed successful compilation and FreeBSD VM installation and operation on an Intel N97 test host. |
| USB | Synthetic keyboard input and mouse enumeration. Physical UPS and YubiKey testing pending. |
| GPU | Negative assignment test only. Physical rendering remains unverified. |
| Firmware | SeaBIOS by default, optional EDK II with per-guest variables |
| Storage | One to four writable raw disks on VirtIO, optional IDE CD-ROM |
| Network | Optional TAP, MTU 1500, existing FreeBSD bridge |

See [validation details](docs/VALIDATION.md), the [serial manager tests](docs/SERIAL-VALIDATION.md)
and [release notes](RELEASE.md) for the exact test boundary.
**Native host validation (maintainer report, 2027-01-01):** on a test host
(FreeBSD 14.5-RELEASE-p5, Intel N97 / VT-x), version 0.12.1-beta was
compiled successfully and a FreeBSD installation using the detached
serial launcher was completed. Normal VM operation was confirmed.
This is a user-reported native result, not a new independent automated
test. Debian installation, physical USB/GPU assignment, other native
hosts and native AMD-V remain outside this specific confirmation.
Live migration and production isolation are outside the tested scope.

## Build on FreeBSD

Install dependencies as root. Build as an ordinary user in an extracted
directory whose path contains no spaces.

```sh
pkg install -y gmake ninja meson pkgconf python312 glib pixman libffi \
    gettext-runtime dtc bison flex perl5 xorriso mtools
tar -xzf qemu-vmm-0.12.1-beta.tar.gz
cd qemu-vmm-0.12.1-beta
JOBS=4 sh build.sh
sh tests/launcher.sh
sh tests/manager-args.sh
sh tests/smoke.sh
```

The archive is self-contained for an AMD64 source build; the guest OS
installation media and FreeBSD packages are separate. See [the fresh-install
checklist](INSTALL.md) before starting on another machine.
Python 3 is selected automatically (or set PYTHON explicitly); no py311-pip
package is required.

The source tree already contains the port. **Do not apply the patch twice.**
[Installation and patch verification](INSTALL.md) covers the alternative
build from the upstream source archive and optional installation.

## Detached serial console and VM management

The recommended [serial VM manager](docs/SERIAL-LAUNCHER.md) is intended
for SSH administration without VNC. QEMU runs in a separate session, with
a private Unix serial socket and separate monitor and diagnostic logs.
Closing SSH or detaching the serial console does not stop the VM.

The following procedure applies to **0.12.1-beta**, on a FreeBSD amd64
host using the stock VMM module. It uses four vCPUs and 2048 MiB RAM.
Run the host commands as root from the extracted project
directory. Commands explicitly marked as guest commands must run inside
the virtual machine.

### 1. Prepare the host

Even if QEMU was already compiled successfully, install the ISO preparation
dependencies:

```sh
pkg install -y xorriso mtools
kldstat -m vmm >/dev/null 2>&1 || kldload vmm
sysctl hw.vmm.maxcpu
install -d -m 700 /usr/local/etc/qemu-vmm /usr/local/qemu
```

- `xorriso` is required for the FreeBSD serial ISO.
- `mtools` is required for the Debian serial EFI installer.
- VM configurations live in `/usr/local/etc/qemu-vmm/`.
- For **new** VMs, keep disks, installation media and UEFI variables
  under `/usr/local/qemu/`. The examples below use this location.

Existing guests need not be moved. If their configuration refers to
`/qemu/`, keep those paths until the VM is stopped and the disk and UEFI
variable file can be safely moved together. Update the corresponding
configuration entries to the new paths; do not create an empty replacement
disk for an already installed system. Never overwrite an existing disk or
UEFI variable store.

For networking, prepare one TAP per guest attached to a LAN bridge (see
[the networking instructions below](#set-up-wired-networking-on-freebsd)).
In this example, `bridge0` contains the physical interface `re0` and
the guest's `tap0`. Use another dedicated TAP for a second VM.

### 2. Install FreeBSD in UEFI serial mode

Create a configuration and a target disk, without overwriting existing files:

```sh
test -e /usr/local/etc/qemu-vmm/freebsd.conf || \
    install -m 600 examples/freebsd-serial.conf /usr/local/etc/qemu-vmm/freebsd.conf
test -e /usr/local/qemu/freebsd.raw || \
    truncate -s 32G /usr/local/qemu/freebsd.raw
vi /usr/local/etc/qemu-vmm/freebsd.conf
```

For a new guest, set these values (choose a MAC unique on the LAN):

```sh
NAME=freebsd
ARCH=amd64
ACCEL=bhyve
CPUS=4
MEMORY=2048
DISK1=/usr/local/qemu/freebsd.raw
UEFI_VARS=/usr/local/qemu/freebsd-vars.fd
TAPS="tap0@02:00:00:00:00:01"
FREEBSD_ISO=/usr/local/qemu/freebsd-serial.iso
DEBIAN_INSTALLER=
INSTALL_ATTACH=yes
GUEST_AGENT=yes
QEMU_ACCEL=no
```

Official installation media:

- [FreeBSD 14.5 bootonly amd64 ISO](https://download.freebsd.org/releases/ISO-IMAGES/14.5/FreeBSD-14.5-RELEASE-amd64-bootonly.iso)
- [FreeBSD 15.2 bootonly amd64 ISO](https://download.freebsd.org/releases/ISO-IMAGES/15.2/FreeBSD-15.2-RELEASE-amd64-bootonly.iso)
- [Debian 13 official netinst ISO directory](https://cdimage.debian.org/debian-cd/current/amd64/iso-cd/)

For FreeBSD 14.5, download the ISO manually and verify the checksum against
the official manifest. Use a new filename if switching releases.

```sh
(
    set -eu
    cd /usr/local/qemu
    iso=FreeBSD-14.5-RELEASE-amd64-bootonly.iso
    base=https://download.freebsd.org/releases/ISO-IMAGES/14.5
    test -e "$iso" || fetch -o "$iso" "$base/$iso"
    test "$(sha256 -q "$iso")" = 33dd8e0bc682a08fc22b67313f44f8932e0e4aef7d2c9004b75840d03c0f79e9
)
```

After successful checksum verification, prepare a separate serial ISO:

```sh
sh freebsd-serial-iso.sh \
    /usr/local/qemu/FreeBSD-14.5-RELEASE-amd64-bootonly.iso \
    /usr/local/qemu/freebsd-serial.iso
```

If the verified serial image already exists, skip this command. The helper
refuses to overwrite existing output. For FreeBSD 15.2, substitute its
official image, verify its own checksum, and use a distinct output name.

Start the installation on the FreeBSD host:

```sh
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/freebsd.conf freebsdinstall
```

Select vt100 if prompted. The serial console attaches automatically when
`INSTALL_ATTACH=yes`. Install on the 32 GiB VirtIO target disk (normally
`vtbd0`), not the ISO. Select DHCP on vtnet0 for the bootonly image.
For a UEFI installation, select GPT with an EFI system partition.

Before finishing, select the installer's final shell **inside the newly
installed FreeBSD system** (not the host) and configure its serial login:

```sh
sysrc -f /boot/loader.conf comconsole_speed=115200 console=comconsole
grep '^ttyu0' /etc/ttys
```

The ttyu0 entry must be enabled (`on` or `onifconsole`). If working from
a live installer shell rather than the final installed-system shell,
check the installed root at /mnt and enter it with `chroot /mnt /bin/sh`
first. Exit the shell and finish the installer.

### 3. First boot after installation

**It is normal for the installer reboot to return control to the host.**
Installation mode deliberately requests `-no-reboot` so that the VM does
not boot the installation medium again.

Once the guest has stopped, use the same configuration to start the
installed system and attach its serial console:

```sh
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/freebsd.conf status
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/freebsd.conf start
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/freebsd.conf console
```

Only run `start` when the VM is stopped. This action boots the installed
disk in the background without any installation medium, even if an ISO
is still configured. Keep the existing disk and UEFI variable file;
there is no need to change the configuration or delete the ISO.

After login inside FreeBSD, check the installed system:

```sh
uname -a
sysctl machdep.bootmethod hw.ncpu
ifconfig vtnet0
df -h
```

### 4. Detach and reconnect the serial console

**Ctrl-O** (hold Control and press the letter O) returns to the host
shell without shutting down the guest. The QEMU process continues to run,
including when the SSH connection is closed.

Reconnect at any time, using an interactive SSH terminal:

```sh
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/freebsd.conf console
```

Ctrl-C is passed to the guest terminal rather than terminating QEMU.
Only one console attachment is allowed at a time. If the screen is blank
after reconnecting, press Enter or Ctrl-L. The `console` action never
starts a stopped VM; use `start` first in that case.

### 5. Install Debian 13 in UEFI serial mode

Use a separate writable disk, UEFI variables and dedicated TAP (tap1 in
this example, already attached to bridge0):

```sh
test -e /usr/local/etc/qemu-vmm/debian.conf || \
    install -m 600 examples/debian-serial.conf /usr/local/etc/qemu-vmm/debian.conf
test -e /usr/local/qemu/debian.raw || \
    truncate -s 32G /usr/local/qemu/debian.raw
vi /usr/local/etc/qemu-vmm/debian.conf
```

Set the paths and settings for the new guest:

```sh
NAME=debian
ARCH=amd64
ACCEL=bhyve
CPUS=4
MEMORY=2048
DISK1=/usr/local/qemu/debian.raw
UEFI_VARS=/usr/local/qemu/debian-vars.fd
TAPS="tap1@02:00:00:00:00:02"
FREEBSD_ISO=
DEBIAN_INSTALLER=/usr/local/qemu/debian-serial.raw
INSTALL_ATTACH=yes
GUEST_AGENT=yes
QEMU_ACCEL=no
```

The 0.12.1-beta serial Debian helper downloads and verifies the Debian 13
netboot files from the official Debian mirror and prepares an EFI FAT
installer disk. It does not need a Debian ISO.

```sh
sh debian-serial-efi.sh /usr/local/qemu/debian-serial.raw
```

After successful preparation (skip it if a verified installer already
exists), launch:

```sh
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/debian.conf debianinstall
```

Install on the 32 GiB writable disk (usually /dev/vdb), not the 256 MiB
installer disk (usually /dev/vda). DHCP, DNS and access to a Debian mirror
are needed. See [Debian installation documentation](docs/DEBIAN.md) for
EFI shell fallback and boot-loader details.

Before reboot, configure the installed Debian system's
`/etc/default/grub` so the kernel command line contains
`console=ttyS0,115200n8`. Preserve existing kernel options. From the
installed system or its chroot run:

```sh
update-grub
systemctl enable serial-getty@ttyS0.service
```

After the installer exits and the VM stops:

```sh
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/debian.conf start
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/debian.conf console
```

Ctrl-O detaches the Debian console exactly as for FreeBSD.

### 6. Daily VM administration

For example, define the configuration once in a host shell:

```sh
CONF=/usr/local/etc/qemu-vmm/freebsd.conf
sh qemu-vm.sh -c "$CONF" status
sh qemu-vm.sh -c "$CONF" console
```

| Action | Result |
| --- | --- |
| `freebsdinstall` | Boot a prepared FreeBSD serial ISO |
| `debianinstall` | Boot a prepared Debian EFI installer |
| `start` | Start an installed system in the background |
| `console` | Attach to the VM serial console; Ctrl-O detaches |
| `status` | Inspect the VM state and PID |
| `stop` | Request graceful shutdown via the guest agent or virtual power button |
| `force-stop` | Abrupt power-off; use only as a last resort |
| `log` | Display the last 100 lines of host QEMU diagnostics |
| `seriallog` | Display the last 100 lines of guest serial output |
| `debug` | Attach the separate QEMU monitor (Ctrl-O detaches) |

Use the Debian configuration instead when managing the Debian VM.
For normal shutdown, use `shutdown -p now` inside FreeBSD or
`systemctl poweroff` inside Debian, or request shutdown from the host
with `sh qemu-vm.sh -c "$CONF" stop`. Check with `status` that the VM
has really stopped before moving or backing up its disks or restarting.
Host diagnostics are normally kept in
`/var/run/qemu-vmm/NAME/qemu.log`, separately from the serial console.

### Troubleshooting and installation media

- `Install xorriso first`: install `xorriso` on the host and retry the
  FreeBSD ISO preparation.
- `Cannot read /qemu/freebsd-serial.iso` (or its new path): verify that
  the serial ISO was created successfully and that `FREEBSD_ISO` names
  that file. No QEMU rebuild is necessary.
- No network in the guest: check the configured TAP, bridge membership
  and DHCP. The manager does not create host interfaces automatically.
- Installer reboot exits QEMU: this is expected. Use `start`, then
  `console`, rather than the installation action again.

The original 0.12.1-beta archive uses explicit local media paths in
the configuration. Automatic ISO fetching through a per-VM URL is
a separate launcher enhancement, not a feature of that archive.
For now, use the official URLs above for manual FreeBSD ISO preparation
or the bundled Debian netboot helper.

The [serial manager guide](docs/SERIAL-LAUNCHER.md) gives further details
on guest agents, multiple TAPs and ARM64 TCG-only launcher testing.
The original foreground `vm.sh` interface remains available.

## First boot

On the host, enable hardware virtualization in the firmware. Load the
stock module as root if necessary. Check the host limit before selecting
the number of virtual CPUs.

```sh
kldstat -m vmm >/dev/null 2>&1 || kldload vmm
sysctl hw.vmm.maxcpu
sh tests/reset.sh 1
```

The reset test creates its own temporary disk. A successful guest boot
writes `AB` to the serial log across a reboot and then powers off.

### Set up wired networking on FreeBSD

Without `--tap`, QEMU-VMM disables networking. Seeing only `lo0` in a
FreeBSD guest is expected. For a FreeBSD bootonly or Debian netinst
network installation, connect the VM to a LAN with DHCP, DNS and a gateway.
FreeBSD disc1 also supports offline installation.

#### Identify the uplink on the host

Run the following as root on the FreeBSD host, outside the VM.

```sh
route -n get default
ifconfig -l
ifconfig bridge0
```

On the tested FreeBSD 14.5 host, the default route used **re0** with
MTU 1500 and gateway 192.168.78.254. The host also had re1 and wg0.
Only re0 was connected to the guest LAN. The gateway belongs to the
router. Do not assign it to the bridge or TAP.

Use the actual wired LAN interface on your host. Check that the switch
accepts another MAC address. A bridge puts the guest directly on the LAN.
If the uplink carries SSH, have console access available before changing
its bridge membership. Leave the host IP and default route in place
during this test.

#### First use on a host with no bridge or TAP

Run the bundled script **once** from the project directory.

```sh
sh network.sh
# Example output: Bridge bridge0, TAP tap0. Launch with --tap tap0
```

The script creates an isolated bridge and adds an active TAP as a member.
It does not attach an uplink or provide DHCP or NAT. Substitute the names
printed by the script in the commands below.

```sh
# Add the physical LAN port only if it is not already a member.
ifconfig bridge0 addm re0
ifconfig bridge0 up
ifconfig bridge0
```

#### Reuse an existing bridge and TAP

If `ifconfig -l` already lists bridge0 and tap0, skip network.sh.
Check membership first. The list of interface names alone does not show
which ports are connected. Expect both `member: re0` and `member: tap0`.

```sh
ifconfig bridge0
ifconfig tap0
# Bring the dedicated TAP back up before launching the VM.
ifconfig tap0 up
```

If a member is missing, add only that member with `ifconfig bridge0 addm tap0`
or `ifconfig bridge0 addm re0` after checking its ownership. Use MTU 1500.
For another running guest, create a separate TAP with `ifconfig tap create`
and add the returned interface to the same bridge. Never share an active TAP.

#### Start the guest and verify DHCP

Stop the previous VM before reusing its disk. The following example assumes
an existing raw disk and installer ISO in the project directory.

```sh
sh vm.sh --name freebsd --cpus 4 --memory 2048 --disk freebsd.raw \
    --cdrom freebsd.iso --boot cdrom --console vnc --tap tap0
```

Select DHCP on **vtnet0** in the FreeBSD installer. In a FreeBSD guest
shell, use the following checks. Run dhclient only if DHCP is not already
running. Substitute your LAN gateway for the example address.

```sh
ifconfig vtnet0
dhclient vtnet0
netstat -rn
ping -c 3 192.168.78.254
getent hosts download.freebsd.org
```

For Debian, select the Ethernet device shown by `ip link`. If the guest
has a NIC but no lease, check bridge membership, link state, LAN DHCP
and host firewall rules. Keep `--tap tap0` when booting the installed OS.

#### Cleanup

The setup above is temporary. Check the interfaces again after a host
reboot. After guest shutdown, remove only interfaces created for this test.
Never destroy a shared bridge or disconnect its uplink.

```sh
ifconfig bridge0 deletem re0
ifconfig bridge0 deletem tap0
ifconfig tap0 destroy
ifconfig bridge0 destroy
```

See the [FreeBSD Handbook](https://docs.freebsd.org/en/books/handbook/virtualization/)
and [optional TAP queue tuning](docs/NETWORK.md). Neither tapq.ko nor
qemu_accel.ko is needed for this configuration.

### FreeBSD guest

Use an amd64 disc1 or bootonly image as `freebsd.iso`. Verify its official
checksum before use. Bootonly requires networking. The examples assume
tap0 is ready. For an offline disc1 install, omit `--tap tap0`.
Use one method at a time. Create the target disk once on the host.

```sh
test -e freebsd.raw || truncate -s 32G freebsd.raw
```

#### Option A — Original ISO and VNC

The BIOS launcher uses VGA with rombar=0. On the host run

```sh
sh vm.sh --name freebsd --cpus 4 --memory 2048 --disk freebsd.raw \
    --cdrom freebsd.iso --boot cdrom --console vnc --tap tap0
```

On the workstation, replace user@host and keep the tunnel open.

```sh
ssh -N -L 5901:127.0.0.1:5901 user@host
```

In another workstation terminal run `vncviewer 127.0.0.1:1`. After installation
remove `--cdrom freebsd.iso --boot cdrom` and keep `--console vnc`.

#### Option B — Serial installer over SSH

The default serial backend connects COM1 to standard input and output.
The guest must select COM1 too. On the FreeBSD host install xorriso
with `pkg install -y xorriso`. The bundled [freebsd-serial-iso.sh](freebsd-serial-iso.sh)
creates a new optical image. It preserves the input, reads both hidden
El Torito boot images and checks their contents after rebuilding the ISO.
The output is for a virtual CD-ROM only. Do not write it to a USB drive.
The original hybrid disk partition table is deliberately omitted.
Use an official amd64 ISO and a new output filename.

Run from the project directory in an interactive SSH terminal.

```sh
sh freebsd-serial-iso.sh freebsd.iso freebsd-serial.iso
sh vm.sh --name freebsd --cpus 4 --memory 2048 --disk freebsd.raw \
    --cdrom freebsd-serial.iso --boot cdrom --console serial --tap tap0
```

Firmware output may be silent until the FreeBSD loader selects COM1.
Select vt100 if prompted. Verify the disk size before installing on vtbd0.

**Before rebooting**, select the installer's final shell in the newly
installed system. Run the following inside that guest chroot only.
From an installer live shell use `chroot /mnt /bin/sh` first, after
checking that /mnt contains the installed root. Never run these commands
on the host.

```sh
sysrc -f /boot/loader.conf comconsole_speed=115200 console=comconsole
grep '^ttyu0' /etc/ttys
```

The ttyu0 login entry should be enabled with `onifconsole` or `on`.
Exit the shell and shut down the guest. Start it from the host without the ISO.

```sh
sh vm.sh --name freebsd --cpus 4 --memory 2048 --disk freebsd.raw \
    --console serial --tap tap0
```

### Debian 13 guest

Place an amd64 Debian 13 netinst image at `debian13.iso`. For package
downloads, attach a TAP on a network with DHCP and a working gateway.

```sh
test -e debian13.raw || truncate -s 32G debian13.raw
sh vm.sh --name debian13 --cpus 4 --memory 2048 --disk debian13.raw \
    --cdrom debian13.iso --boot cdrom --console vnc --tap tap0
```

Use a dedicated TAP that already exists, or omit `--tap tap0` for an offline
installation. VNC listens without authentication on host loopback port
5901. Use a trusted host and an SSH tunnel. Run one VNC instance at a time.
Serial output remains connected to the terminal. After installation,
omit the CD-ROM options and use the same disk. The default serial console
requires a guest configured for COM1.

- [FreeBSD installation and serial console](docs/FREEBSD.md)
- [Debian 13 installation and GRUB](docs/DEBIAN.md)
- [TAP, bridges and optional queue tuning](docs/NETWORK.md)
- [Accelerator and receive path](docs/ARCHITECTURE.md)
- [Performance and limitations](docs/PERFORMANCE.md)

## UEFI installation over SSH

Run these examples from the build directory's parent on FreeBSD amd64.
Use a fresh disk and a separate writable EDK II variable file for each VM.
The launcher creates missing variable files. Keep them with their disks.
These tests use the stock vmm module, no GPU assignment and no qemu_accel.
Use the wired networking instructions above first. Run one guest at a time
on tap0 and bring it back up before each launch.

```sh
pkg install -y xorriso mtools
mkdir -p guests
sh tests/launcher.sh
ifconfig bridge0
ifconfig tap0 up
```

### FreeBSD 14.5 UEFI on COM1

Start with the official amd64 bootonly image. This installer needs network
access. The helper adds the serial settings and checks both boot images.

```sh
(
    set -eu
    iso=FreeBSD-14.5-RELEASE-amd64-bootonly.iso
    test ! -e "guests/$iso" || echo "Checking existing ISO"
    test -e "guests/$iso" || fetch -o "guests/$iso" \
        "https://download.freebsd.org/releases/ISO-IMAGES/14.5/$iso"
    test "$(sha256 -q "guests/$iso")" = 33dd8e0bc682a08fc22b67313f44f8932e0e4aef7d2c9004b75840d03c0f79e9
    sh freebsd-serial-iso.sh "guests/$iso" guests/freebsd145-serial.iso
    test ! -e guests/freebsd145-efi.raw
    truncate -s 32G guests/freebsd145-efi.raw
)
```

Continue only after successful preparation. To retry a boot, skip preparation.

```sh
sh vm.sh --name freebsd145 --cpus 4 --memory 2048 --console serial \
    --uefi guests/freebsd145-vars.fd --disk guests/freebsd145-efi.raw \
    --cdrom guests/freebsd145-serial.iso --boot cdrom --tap tap0
```

Select vt100 if prompted. In the installer shell check
`sysctl machdep.bootmethod hw.ncpu kern.disks` and `tty`.
Expect UEFI, four CPUs and vtbd0. Install on the 32 GiB disk with GPT
and an EFI system partition. Keep COM1 enabled in the installed system
as described in Option B. After shutdown, rerun the command without
`--cdrom guests/freebsd145-serial.iso --boot cdrom`.

### Debian 13 UEFI on COM1

[debian-serial-efi.sh](debian-serial-efi.sh) creates a 256 MiB FAT32
VirtIO installer disk from the Trixie amd64 netboot kernel and initrd.
It checks both against Debian's SHA256SUMS over HTTPS, reads back the
three FAT files and refuses existing output paths. The VM needs DHCP,
DNS and access to a Debian mirror. No Debian ISO is needed.

```sh
(
    set -eu
    sh debian-serial-efi.sh guests/debian13-installer.raw
    test ! -e guests/debian13-efi.raw
    truncate -s 32G guests/debian13-efi.raw
)
```

After successful preparation, start with the installer disk first.

```sh
ifconfig tap0 up
sh vm.sh --name debian13 --cpus 4 --memory 2048 --console serial \
    --uefi guests/debian13-vars.fd --disk guests/debian13-installer.raw \
    --disk guests/debian13-efi.raw --tap tap0
```

The EDK II shell fallback is intentional. Wait for startup.nsh.
If the shell prompt remains, run `map -r`, then `fs0:` and `ls`.
On the filesystem containing linux.efi and initrd.gz, run the following
directly if automatic startup failed.

```text
linux.efi initrd=\initrd.gz console=ttyS0,115200n8 DEBIAN_FRONTEND=text
```

Check `test -d /sys/firmware/efi && echo UEFI`, `cat /sys/devices/system/cpu/online`
and `cat /proc/partitions` in the installer shell.
**Install Debian and its EFI system partition on the 32 GiB disk**
(usually /dev/vdb). Leave the 256 MiB installer (usually /dev/vda)
untouched. Use UUIDs for mounts because disk names can change.
Use GRUB EFI and keep `console=ttyS0,115200n8` in the installed kernel
command line. See [Debian serial settings](docs/DEBIAN.md) for GRUB
and serial login configuration. Shut down and remove the installer disk.

```sh
ifconfig tap0 up
sh vm.sh --name debian13 --cpus 4 --memory 2048 --console serial \
    --uefi guests/debian13-vars.fd --disk guests/debian13-efi.raw --tap tap0
```

## Individual USB devices

A VM can use up to four explicitly selected devices on one virtual xHCI
controller. The rest of the physical USB controller stays on FreeBSD.
No USB device is forwarded by default. USB alone needs neither ppt nor
an IOMMU. QEMU links against the base system's libusb compatibility API.
Use a fresh build directory after upgrading from 0.11.

On the FreeBSD host, list devices and inspect each selected address.

```sh
usbconfig list
usbconfig -d ugen0.2 dump_device_desc
usbconfig -d ugen0.3 dump_device_desc
```

Read idVendor and idProduct. The following example assumes a dedicated
lab UPS at ugen0.2 and a test YubiKey at ugen0.3. Replace **both** addresses
and IDs with the values on the current host. Use an existing installed
UEFI guest and its own variable store.

```sh
sh vm.sh --name debian13 --cpus 4 --memory 2048 \
    --disk guests/debian13-efi.raw --uefi guests/debian13-vars.fd \
    --usb ugen0.2@051d:0002 --usb ugen0.3@1050:0407
```

- A short selector such as `--usb 1050:0407` requires exactly one matching
  non-hub device visible to libusb. For identical models, specify each
  address explicitly. Bus zero is valid. VID and PID are four hex digits.
- USB addresses can change after a disconnect. Verify them before each
  launch. IDs identify a model, not an individual unit or a trusted identity.
  Strict mode opens once and does not rescan after removal. Stop the VM,
  check the device again and restart to reconnect.
- QEMU must be able to access the selected USB device and may detach its
  kernel driver. Stop competing consumers only on a test system. Check
  driver ownership after shutdown. Reconnection may be needed. Avoid
  granting unrestricted access to all USB nodes.
- Strict mode skips QEMU's explicit libusb reset calls on guest reset,
  failure and close. A guest can still configure or send commands to the
  device. Do not rely on this option for power or access control.
- The whole composite device is exposed to the guest. Keep an independent
  login method. Never forward the host's only authentication key or a UPS
  responsible for host shutdown to an untrusted guest. For shared UPS
  monitoring, consider keeping NUT on the host and querying it over the LAN.
- Live migration, automatic reattachment and interface-level sharing are
  outside this mode. Keep a separate serial or VNC console.

### Guest checks

On Debian 13, use `lsusb` and `lsusb -t`. On FreeBSD, use `usbconfig list`.
Guest USB addresses differ from host addresses. With the appropriate guest
tools installed, `ykman list` and `fido2-token -L` check key discovery.
Use a spare test key for functional testing. OTP, FIDO and CCID support
depends on the enabled interfaces, guest drivers and service access.

For a supported HID UPS with Network UPS Tools, configure the guest's
`ups.conf` with the actual USB IDs. This example uses a dedicated test unit.

```ini
[labups]
    driver = usbhid-ups
    port = auto
    vendorid = 051d
    productid = 0002
```

After starting the guest's NUT driver and server, read status with
`upsc labups@localhost ups.status`. Verify monitoring continuity after
shutdown. Do not test forced shutdown on a production UPS.

## Secondary GPU

Use `sh tests/gpu-audit.sh` for a read-only inventory. Follow the
[GPU procedure](docs/GPU.md) before considering `--gpu 1/0/0`.
The guest needs UEFI, a dedicated secondary card reserved for ppt and
a working host IOMMU. The integrated Intel N97 display on bus zero is
excluded. The launcher never changes driver bindings for PCI devices.

## Networking defaults

The launcher selects a 16-packet TX burst and adaptive timing. A dedicated
TAP reader feeds a single-producer, single-consumer ring. The consumer
handles up to 64 packets per callback and groups used-ring updates at
16 descriptors or at the end of the callback. The fixed time budget is off.

## Source and licenses

The [QEMU patch](patches/qemu-11.1.4-freebsd-vmm.patch) and
[SeaBIOS patch](patches/seabios-freebsd-vmm.patch) are included for review.
See [COPYING](COPYING), the [QEMU license inventory](sources/qemu-11.1.4/LICENSE),
[SeaBIOS licensing](sources/seabios/COPYING) and the notices in individual
files. The project builds on QEMU, FreeBSD bhyve, SeaBIOS and VirtIO.
