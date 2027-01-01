#!/bin/sh
# A detached QEMU-VMM service with serial console, adapted from the
# September 2024 Orange Pi launcher. Configuration is trusted shell code.
set -efu
umask 077
root=$(CDPATH= cd "$(dirname "$0")" && pwd)
fail() { echo "$*" >&2; exit 2; }
usage() {
    cat <<'HELP'
Usage: qemu-vm.sh [-c CONFIG] ACTION
  freebsdinstall   Boot the prepared serial FreeBSD ISO and attach
  debianinstall    Boot the prepared Debian 13 EFI installer and attach
  start            Start the installed system in the background
  console          Attach/detach the serial terminal (Ctrl-O)
  status           Query VM state
  stop             Guest-agent shutdown, or virtual power button
  force-stop       Abrupt shutdown (may lose guest data)
  debug            Attach the separate QEMU monitor (Ctrl-O)
  log              Show host QEMU diagnostics
  seriallog        Show guest serial output
Set INSTALL_ATTACH=no in the configuration for unattended installation boot.
Default config: /usr/local/etc/qemu-vmm/guest.conf
HELP
}
config=/usr/local/etc/qemu-vmm/guest.conf
if [ "${1:-}" = -c ]; then
    [ "$#" -ge 3 ] || fail 'Missing configuration or action'
    config=$2
    shift 2
fi
[ "$#" -eq 1 ] || { usage; exit 2; }
action=$1
case "$action" in -h|--help|help) usage; exit 0 ;; esac
[ -r "$config" ] || fail "Missing configuration: $config"
case "$config" in /*) ;; *) config="$PWD/$config" ;; esac

# Defaults can be overridden in the per-VM configuration.
NAME=guest
ARCH=auto
ACCEL=bhyve
CPUS=4
MEMORY=2048
RUNTIME_ROOT=/var/run/qemu-vmm
DISK1= DISK2= DISK3= DISK4=
TAPS= UUID= UEFI_VARS= FIRMWARE_CODE= FIRMWARE_TEMPLATE=
FREEBSD_ISO= DEBIAN_INSTALLER=
GUEST_AGENT=yes USB_DEVICES= GPU= QEMU_ACCEL=no INSTALL_ATTACH=yes
# shellcheck source=/dev/null
. "$config"
case "$NAME" in ''|*[!A-Za-z0-9._-]*|.|..) fail 'Invalid VM name' ;; esac
case "$RUNTIME_ROOT" in /*) ;; *) fail 'RUNTIME_ROOT must be absolute' ;; esac
runtime=$RUNTIME_ROOT/$NAME
python=${PYTHON:-python3}
if [ -z "${PYTHON:-}" ] && ! command -v "$python" >/dev/null; then
    for candidate in python3.12 python3.13 python3.14 python3.11; do
        if command -v "$candidate" >/dev/null; then python=$candidate; break; fi
    done
fi
command -v "$python" >/dev/null || fail "Missing $python (install Python 3)"
control=$root/qemu-vm-control.py
# Optional override for a separately installed QEMU binary.
if [ -n "${QEMU_BIN:-}" ]; then export QEMU_BIN; fi

case "$action" in
    console|debug|status|stop|force-stop)
        exec "$python" "$control" "$runtime" "$action" ;;
    log|seriallog)
        case "$action" in log) logfile=qemu.log ;; *) logfile=serial.log ;; esac
        [ -f "$runtime/$logfile" ] || fail 'No log yet'
        exec tail -n 100 "$runtime/$logfile" ;;
    start|freebsdinstall|debianinstall) ;;
    *) usage; exit 2 ;;
esac
[ -n "$DISK1" ] || fail 'Set DISK1 in the configuration'
set -- sh "$root/vm.sh" --name "$NAME" --cpus "$CPUS" --memory "$MEMORY" \
    --console serial --runtime "$runtime" --accel "$ACCEL"
[ "$ARCH" = auto ] || set -- "$@" --arch "$ARCH"
[ -z "$UUID" ] || set -- "$@" --uuid "$UUID"
for disk in "$DISK1" "$DISK2" "$DISK3" "$DISK4"; do
    [ -z "$disk" ] || set -- "$@" --disk "$disk"
done
for tap in $TAPS; do set -- "$@" --tap "$tap"; done
[ -z "$UEFI_VARS" ] || set -- "$@" --uefi "$UEFI_VARS"
[ -z "$FIRMWARE_CODE" ] || set -- "$@" --firmware-code "$FIRMWARE_CODE"
[ -z "$FIRMWARE_TEMPLATE" ] || set -- "$@" --firmware-template "$FIRMWARE_TEMPLATE"
case "$GUEST_AGENT" in yes) set -- "$@" --guest-agent ;; no) ;; *) fail 'GUEST_AGENT: yes or no' ;; esac
case "$QEMU_ACCEL" in yes) [ "$ACCEL" = bhyve ] || fail 'QEMU_ACCEL requires bhyve'; set -- "$@" --qemu-accel ;; no) ;; *) fail 'QEMU_ACCEL: yes or no' ;; esac
for usb in $USB_DEVICES; do set -- "$@" --usb "$usb"; done
[ -z "$GPU" ] || set -- "$@" --gpu "$GPU"
case "$action" in
    freebsdinstall)
        [ -n "$FREEBSD_ISO" ] || fail 'Set FREEBSD_ISO to the prepared serial ISO'
        set -- "$@" --cdrom "$FREEBSD_ISO" --boot cdrom ;;
    debianinstall)
        [ -n "$DEBIAN_INSTALLER" ] && [ -n "$UEFI_VARS" ] ||
            fail 'Set DEBIAN_INSTALLER (prepared EFI raw image) and UEFI_VARS'
        set -- "$@" --installer-disk "$DEBIAN_INSTALLER" --boot installer ;;
    start) ;;
esac
"$python" "$control" "$runtime" start -- "$@"
if [ "$action" != start ] && [ "$INSTALL_ATTACH" = yes ]; then
    if [ -t 0 ]; then
        exec "$python" "$control" "$runtime" console
    else
        echo 'No interactive terminal; use the console command over ssh -t.'
    fi
fi
