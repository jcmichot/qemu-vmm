# Build and installation on a fresh FreeBSD AMD64 host

## 1. Check the host and verify the distribution

Run the following on each host independently. Intel VT-x/EPT or AMD-V/NPT
must be enabled. Check the host's available CPU and memory resources.
FreeBSD 14.5 and 15.2 are the target releases. The AMD64 backend is the
one included in this build.

```sh
freebsd-version -kru
uname -m
sysctl hw.model hw.ncpu hw.physmem
kldstat -m vmm >/dev/null 2>&1 || kldload vmm
sysctl hw.vmm.maxcpu
```

On an Intel host, `sysctl hw.vmm.vmx.cap` displays VMM capabilities.
Do not unload VMM while any VM is running. Nothing in this installation
replaces the stock module. Physical USB and GPU assignment are optional
experiments; leave them disabled until ordinary virtual machines work.

Transfer the tarball and its SHA256 file to a fresh directory, for example
/root on a test host. The following verifies the archive before unpacking.
Do not delete or overwrite earlier releases, guest disks, or EFI stores.

```sh
cd /root
(
    set -eu
    archive=qemu-vmm-0.12.1-beta.tar.gz
    expected=$(awk 'NR == 1 {print $1}' "$archive.sha256")
    test "${#expected}" -eq 64
    test "$(sha256 -q "$archive")" = "$expected"
    test ! -e qemu-vmm-0.12.1-beta
    tar -xzf "$archive"
)
cd qemu-vmm-0.12.1-beta
```

The archive contains the already-patched QEMU tree, cumulative patch,
firmware, launcher, tests and optional module sources. No older QEMU-VMM
release, upstream download, Git checkout or patch application is needed.
The guest installer media are not bundled.

## 2. Install build dependencies and compile

As root, install the packages. Use a regular build user where practical.

```sh
pkg install -y gmake ninja meson pkgconf python312 glib pixman libffi \
    gettext-runtime dtc bison flex perl5 xorriso mtools
JOBS=4 sh build.sh
sh tests/launcher.sh
sh tests/manager-args.sh
sh tests/smoke.sh
```

If a repository offers a different supported Python version, substitute
its package and set PYTHON to the corresponding executable. Do not
require a separately packaged py311-pip. The configure script includes
local wheels for its Python build requirements.

Both Intel test hosts can use four build jobs. Adjust JOBS according to
available RAM and load. On a larger host, JOBS=8 is also possible; this
is independent of the number of vCPUs given to each guest. Ninja prints
progress and can resume an interrupted compilation. The resulting binary
is build/qemu-system-x86_64. The build targets the system emulator, not
every upstream QEMU tool or architecture.

The following stock VMM checks use disposable disks. Each reset check is
bounded to 60 seconds. Use four vCPUs only if the host supports at least
four. Run them before allocating devices or creating a persistent guest.

```sh
sha256 /boot/kernel/vmm.ko
sh tests/reset.sh 1
sh tests/reset.sh 4
sha256 /boot/kernel/vmm.ko
```

Optional runtime installation as root (first shut down any VMs using an
older installed runtime):

```sh
sh install.sh
```

The default location is /usr/local/libexec/qemu-vmm. PREFIX and DESTDIR
are supported. The system QEMU, guest disks, existing configuration and
kernel modules are not replaced. It is also possible to run the scripts
directly from the extracted release; choose one runtime per guest.

## 3. Prepare the host network

Use `route -n get default`, `ifconfig -l` and `ifconfig bridge0` to
identify the actual uplink and bridge membership.

In the Intel N97 test configuration, the wired interface was re0, and
bridge0/tap0 were already present. Reuse an existing correctly configured
bridge. On any other host, determine its actual interface names rather
than assuming re0. See the [README](README.md#set-up-wired-networking-on-freebsd)
for a new bridge and attachment to the LAN. Do not alter the uplink
remotely without recovery console access. No global network settings
are required. The optional TAP queue module can be tested later.

Use one dedicated TAP per concurrently running VM. If tap0 belongs to
the FreeBSD guest, create and attach another TAP for Debian, using the
name returned by ifconfig:

```sh
ifconfig tap0 up
# Only if a dedicated second TAP does not already exist:
tap=$(ifconfig tap create)
ifconfig bridge0 addm "$tap"
ifconfig "$tap" up
echo "Second TAP: $tap"
```

Adjust the example configuration for the actual TAP. Use unique MAC
addresses for every guest across both hosts.

## 4. Prepare and install guests in serial mode

The following example uses 4 vCPUs and 2048 MiB per guest, two distinct
TAPs and separate raw disks and UEFI variables. Run in the release root,
or the installed runtime directory. Do not overwrite existing data.

```sh
install -d -m 700 /usr/local/etc/qemu-vmm /qemu
test -e /usr/local/etc/qemu-vmm/freebsd.conf || \
    install -m 600 examples/freebsd-serial.conf /usr/local/etc/qemu-vmm/freebsd.conf
test -e /usr/local/etc/qemu-vmm/debian.conf || \
    install -m 600 examples/debian-serial.conf /usr/local/etc/qemu-vmm/debian.conf
test -e /qemu/freebsd.raw || truncate -s 32G /qemu/freebsd.raw
test -e /qemu/debian.raw || truncate -s 32G /qemu/debian.raw
vi /usr/local/etc/qemu-vmm/freebsd.conf
vi /usr/local/etc/qemu-vmm/debian.conf
```

These files are trusted shell configuration. Verify TAPS, disk paths,
CPU and memory counts, and assign unique MAC addresses on every host.
Keep QEMU_ACCEL=no, USB_DEVICES empty, and GPU empty for installation.
For FreeBSD copy a verified official AMD64 disc1 or bootonly ISO into
/qemu/freebsd.iso. Prepare the serial ISO and boot the installer:

```sh
sh freebsd-serial-iso.sh /qemu/freebsd.iso /qemu/freebsd-serial.iso
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/freebsd.conf freebsdinstall
```

For Debian 13 prepare a bootable read-only netboot image. Debian's
network installer requires DHCP or a manually configured route and DNS.

```sh
sh debian-serial-efi.sh /qemu/debian-serial.raw
sh qemu-vm.sh -c /usr/local/etc/qemu-vmm/debian.conf debianinstall
```

The Debian installer disk can be /dev/vda: select the separate 32 GiB
target, not the 256 MiB read-only installer. Follow the
[serial manager guide](docs/SERIAL-LAUNCHER.md) for enabling serial login
in the installed OS and stopping before its first normal boot.

## 5. Daily operation

Use the configuration for the guest to be managed. Normal start omits
installation media. Closing SSH or detaching does not stop the VM.

```sh
conf=/usr/local/etc/qemu-vmm/freebsd.conf
sh qemu-vm.sh -c "$conf" start
sh qemu-vm.sh -c "$conf" console
# Ctrl-O detaches; Ctrl-C is sent to the guest.
sh qemu-vm.sh -c "$conf" status
sh qemu-vm.sh -c "$conf" log
sh qemu-vm.sh -c "$conf" stop
```

The stop action requests guest shutdown; verify with status. Force-stop
is explicit and can cause data loss. No additional kernel module is
needed. See [release notes](RELEASE.md) for the test boundaries.

Firmware and pc-bios data must stay alongside the binary.

## Reapply the cumulative patch

The bundled sources/qemu-11.1.4 tree is already patched. To reconstruct
the port independently, place the official qemu-11.1.4.tar.xz alongside
this directory. Use a fresh directory for extraction.

```sh
root=$PWD
archive=$root/../qemu-11.1.4.tar.xz
(
    set -eu
    test "$(sha256 -q "$archive")" = 2ec793f6eb71425797906837e05f7539df2ba580810d5bcfcbb06f2dc9b07458
    mkdir upstream
    tar -xf "$archive" -C upstream
    cd upstream/qemu-11.1.4
    mkdir -p target/i386/bhyve
    patch -f -F0 -p1 < "$root/patches/qemu-11.1.4-freebsd-vmm.patch"
    awk '/^\+\+\+ b\// {print substr($2,3)}' "$root/patches/qemu-11.1.4-freebsd-vmm.patch" |
        while read -r file; do cmp "$file" "$root/sources/qemu-11.1.4/$file" || exit 1; done
)
```

Use `QEMU_SRC="$PWD/upstream/qemu-11.1.4" BUILD_DIR=build-upstream sh build.sh`
for a separate build. The local patch check used reconstructed upstream files,
not a new download. The bundle contains the QEMU sources for this target and
omits unrelated ROM source submodules. It is not a byte-for-byte upstream mirror.

## Firmware

The supplied SeaBIOS snapshot has no recorded upstream commit ID. Its source
is unpatched. On Linux with GNU make, Python 3 and a GCC toolchain supporting
32-bit code, run `sh firmware/build.sh` to rebuild both variants. Build IDs
can differ. The two images are supplied for normal FreeBSD use.

