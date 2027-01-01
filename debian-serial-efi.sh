#!/bin/sh
# Build a Debian 13 netboot disk for the EDK II shell on FreeBSD.
set -eu
umask 077
fail() { echo "$*" >&2; exit 1; }
arch=amd64
if [ "${1:-}" = --arch ]; then
    [ "$#" -ge 3 ] || fail "Usage: sh $0 [--arch amd64|arm64] OUTPUT.raw"
    arch=$2
    shift 2
fi
[ "$#" -eq 1 ] || fail "Usage: sh $0 [--arch amd64|arm64] OUTPUT.raw"
case "$arch" in
    amd64) serial=ttyS0 ;;
    arm64) serial=ttyAMA0 ;;
    *) fail 'Choose amd64 or arm64' ;;
esac
out=$1
case "$out" in
    ""|-*|*,*|*/|/dev/*) fail "Choose a regular output file" ;;
esac
[ ! -e "$out" ] && [ ! -L "$out" ] || fail "Refusing to overwrite $out"
for tool in fetch sha256 truncate mformat mcopy cmp; do
    command -v "$tool" >/dev/null || fail "Missing $tool (install mtools for mformat and mcopy)"
done

# Stage next to the destination for a no-clobber hard link at the end.
tmp=$(mktemp -d "$(dirname "$out")/.debian-efi.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
base=https://deb.debian.org/debian/dists/trixie/main/installer-$arch/current/images
dir=netboot/debian-installer/$arch

echo "1/3 Fetching Debian 13 installer checksums"
fetch -o "$tmp/SHA256SUMS" "$base/SHA256SUMS"
for name in linux initrd.gz; do
    expected=$(awk -v path="$dir/$name" '
        $2 == "./" path || $2 == path { print $1 }
    ' "$tmp/SHA256SUMS")
    [ "${#expected}" -eq 64 ] || fail "Missing or ambiguous checksum for $name"
    echo "2/3 Downloading and checking $name"
    fetch -o "$tmp/$name" "$base/$dir/$name"
    [ "$(sha256 -q "$tmp/$name")" = "$expected" ] || fail "Checksum mismatch for $name"
done

# The firmware shell runs this file from the first FAT filesystem.
mv "$tmp/linux" "$tmp/linux.efi"
printf '%s\r\n' 'fs0:' \
    "linux.efi initrd=\\initrd.gz console=$serial,115200n8 DEBIAN_FRONTEND=text" \
    > "$tmp/startup.nsh"

echo "3/3 Formatting and checking the temporary FAT32 image"
img=$tmp/installer.raw
truncate -s 256M "$img"
mformat -i "$img" -F ::
for name in linux.efi initrd.gz startup.nsh; do
    mcopy -i "$img" "$tmp/$name" "::$name"
    mcopy -i "$img" "::$name" "$tmp/check-$name"
    cmp "$tmp/$name" "$tmp/check-$name"
done

ln "$img" "$out"
sha256 "$out"
echo "Installer ready. Use as the first VirtIO disk. Install Debian on a separate disk."
