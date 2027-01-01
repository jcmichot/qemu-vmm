#!/bin/sh
# Create a separate serial installer from a FreeBSD amd64 or arm64 ISO.
set -eu
arch=amd64
if [ "${1:-}" = --arch ]; then
    [ "$#" -ge 4 ] || { echo "Usage: $0 [--arch amd64|arm64] input.iso output.iso" >&2; exit 2; }
    arch=$2; shift 2
fi
[ "$#" -eq 2 ] || { echo "Usage: $0 [--arch amd64|arm64] input.iso output.iso" >&2; exit 2; }
case "$arch" in amd64) platforms="BIOS UEFI" ;; arm64) platforms=UEFI ;; *) echo 'Choose amd64 or arm64' >&2; exit 2 ;; esac
src=$1
dst=$2
[ -f "$src" ] && [ -r "$src" ] || { echo "Cannot read $src" >&2; exit 1; }
if [ -e "$dst" ] || [ -L "$dst" ]; then
    echo "Refusing to overwrite $dst" >&2
    exit 1
fi
command -v xorriso >/dev/null || { echo "Install xorriso first" >&2; exit 1; }
tmp=$(mktemp -d "$(dirname "$dst")/.serial-iso.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
# Preserve any existing local loader settings.
tar -tf "$src" > "$tmp/files"
entry=$(grep -E '^(\./)?boot/loader.conf.local$' "$tmp/files" | head -1)
if [ -n "$entry" ]; then
    tar -xOf "$src" "$entry" > "$tmp/local"
fi
cat >> "$tmp/local" <<'CONF'

comconsole_speed="115200"
console="comconsole"
CONF
chmod 644 "$tmp/local"
# FreeBSD makefs hides the boot images. Extract their original extents.
# LBA counts 2048-byte blocks, while Ldsiz counts 512-byte sectors.
extract_boot() {
    xorriso -indev "$1" -report_el_torito plain -end > "$tmp/report"
    for platform in $platforms; do
        extent=$(awk -v p="$platform" '
            $1 == "El" && $4 == "img" && $7 == p && $8 == "y" && $9 == "none" {
                print $12, $13
            }' "$tmp/report")
        set -- $extent
        [ "$#" -eq 2 ] || { echo "Expected one $platform boot entry" >&2; exit 1; }
        case "$1$2" in *[!0-9]*) exit 1 ;; esac
        [ "$1" -gt 0 ] && [ "$1" -le 65535 ] && [ "$2" -gt 0 ] || exit 1
        dd if="$src_image" of="$tmp/$platform.img" bs=512 skip="$((4 * $2))" count="$1" 2>/dev/null
        test "$(wc -c < "$tmp/$platform.img")" -eq "$((512 * $1))"
    done
}
src_image=$src
extract_boot "$src"
for platform in $platforms; do
    cp "$tmp/$platform.img" "$tmp/$platform.orig"
done
# Drop stale hybrid disk partition offsets. Output is an optical image.
dd if=/dev/zero of="$tmp/zero" bs=32768 count=1 2>/dev/null
set -- -abort_on FAILURE -indev "$src" -outdev "$tmp/out.iso" \
    -boot_image any discard -boot_image any system_area="$tmp/zero" -overwrite on \
    -map "$tmp/local" /boot/loader.conf.local
if [ "$arch" = amd64 ]; then
    set -- "$@" -map "$tmp/BIOS.img" /boot/serial-bios.img \
        -boot_image any bin_path=/boot/serial-bios.img \
        -boot_image any load_size=2048 -boot_image any next
fi
set -- "$@" -map "$tmp/UEFI.img" /boot/serial-efi.img \
    -boot_image any efi_path=/boot/serial-efi.img -commit -end
xorriso "$@"
tar -xOf "$tmp/out.iso" boot/loader.conf.local > "$tmp/check"
cmp "$tmp/local" "$tmp/check"
src_image=$tmp/out.iso
extract_boot "$src_image"
for platform in $platforms; do
    cmp "$tmp/$platform.orig" "$tmp/$platform.img"
done
ln "$tmp/out.iso" "$dst"
sha256 "$dst"
