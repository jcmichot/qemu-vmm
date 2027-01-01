#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
root=$PWD
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cp -R sources/seabios "$tmp/src"
cd "$tmp/src"
cp "$root/firmware/seabios.config" .config
# Apply only the timer change to the single-CPU image.
sed '/^--- a\/src\/fw\/smp.c/,$d' "$root/patches/seabios-freebsd-vmm.patch" | patch -f -F0 -p1
make olddefconfig
make -j4
cp out/bios.bin "$tmp/up.bin"
sed -n '/^--- a\/src\/fw\/smp.c/,$p' "$root/patches/seabios-freebsd-vmm.patch" | patch -f -F0 -p1
make -j4
cp out/bios.bin "$root/firmware/bios.bin"
cp "$tmp/up.bin" "$root/firmware/bios-up.bin"
