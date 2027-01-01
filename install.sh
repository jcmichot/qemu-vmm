#!/bin/sh
# Install a self-contained runtime, leaving system QEMU and vmm unchanged.
set -eu
cd "$(dirname "$0")"
dest=${DESTDIR:-}${PREFIX:-/usr/local}/libexec/qemu-vmm
install -d "$dest/build" "$dest/firmware" "$dest/sources/qemu-11.1.4"
install -m 755 build/qemu-system-x86_64 "$dest/build/"
install -m 755 vm.sh qemu-vm.sh qemu-vm-control.py network.sh freebsd-serial-iso.sh debian-serial-efi.sh "$dest/"
install -m 644 firmware/*.bin firmware/*.fd "$dest/firmware/"
cp -R sources/qemu-11.1.4/pc-bios "$dest/sources/qemu-11.1.4/"

# Examples are reference files only. Do not overwrite any live guest configuration.
install -d "$dest/examples" "$dest/docs"
install -m 644 examples/*.conf "$dest/examples/"
install -m 644 README.md INSTALL.md RELEASE.md VERSION "$dest/"
cp -R docs/. "$dest/docs/"
