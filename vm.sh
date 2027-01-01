#!/bin/sh
# Keep every QEMU argument separate. Only explicitly named raw disks are writable.
set -eu
root=$(CDPATH= cd "$(dirname "$0")" && pwd)
fail() { echo "$*" >&2; exit 2; }
image() {
    [ -f "$1" ] && [ -r "$1" ] || fail "Cannot read $1"
    case "$1" in *,*) fail 'Commas in image paths are unsupported';; esac
    realpath "$1"
}
name=guest cpus=1 ram=2048 boot=disk console=serial taps= cdrom= count=0
arch= runtime= installer= firmware_code= firmware_template= uuid=
agent=0
accel=bhyve gpu= vars= usb= usb_count=0
unset QEMU_VMM_GPU
while [ "$#" -gt 0 ]; do
    case "$1" in
        --help) echo 'vm.sh --disk FILE [--disk FILE ...] [--name NAME] [--cpus N] [--memory MiB] [--cdrom ISO --boot cdrom] [--console serial|vnc] [--tap tapN[@MAC] ...] [--arch amd64|arm64] [--accel bhyve|tcg] [--runtime DIR] [--guest-agent] [--installer-disk RAW] [--firmware-code FILE --firmware-template FILE] [--uefi VARS.fd] [--usb [ugenBUS.ADDR@]VID:PID ...] [--gpu BUS/SLOT/FUNCTION] [--qemu-accel]'; exit 0 ;;
        --qemu-accel) accel=bhyve,qemu-accel=on; shift; continue ;;
        --guest-agent) agent=1; shift; continue ;;
    esac
    [ "$#" -ge 2 ] || fail "Missing value for $1"
    case "$1" in
        --name) name=$2 ;;
        --arch) arch=$2 ;;
        --accel) case $2 in bhyve|tcg) accel=$2 ;; *) fail 'Choose bhyve or tcg' ;; esac ;;
        --runtime) runtime=$2 ;;
        --uuid) uuid=$2 ;;
        --installer-disk) installer=$(image "$2") ;;
        --firmware-code) firmware_code=$(image "$2") ;;
        --firmware-template) firmware_template=$(image "$2") ;;
        --cpus) cpus=$2 ;;
        --memory) ram=$2 ;;
        --boot) boot=$2 ;;
        --console) console=$2 ;;
        --uefi) vars=$2 ;;
        --gpu) gpu=$2 ;;
        --usb)
            # Validate before word splitting or building a QEMU option string.
            case $2 in ''|*[!0-9a-fA-Fugen@.:]*) fail 'Invalid USB selector' ;; esac
            printf '%s\n' "$2" | LC_ALL=C grep -Eq '^(ugen(0|[1-9][0-9]{0,2})\.[1-9][0-9]{0,2}@)?[0-9a-fA-F]{4}:[0-9a-fA-F]{4}$' ||
                fail 'Use --usb [ugenBUS.ADDR@]VID:PID'
            selector=$(printf '%s' "$2" | tr A-F a-f)
            ids=${selector##*@}
            case $ids in 0000:*|*:0000) fail 'USB wildcard refused' ;; esac
            if [ "$selector" != "$ids" ]; then
                loc=${selector%@*}
                bus=${loc#ugen}
                [ "${bus%.*}" -le 255 ] && [ "${bus#*.}" -le 127 ] ||
                    fail 'USB address out of range'
            fi
            for prev in $usb; do
                case $prev in "$ids"|*@"$selector"|"$selector") fail 'Duplicate USB selector' ;; esac
                if [ "$selector" != "$ids" ] && [ "${prev%@*}" = "$loc" ]; then
                    fail 'Duplicate USB address'
                fi
            done
            usb_count=$((usb_count+1))
            [ "$usb_count" -le 4 ] || fail 'At most four USB devices'
            usb="$usb $selector" ;;
        --tap)
            printf '%s\n' "$2" | LC_ALL=C grep -Eq '^tap[0-9]+(@([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2})?$' ||
                fail 'Use --tap tapN[@MAC]'
            for previous in $taps; do
                [ "${previous%%@*}" != "${2%%@*}" ] || fail 'Duplicate TAP'
            done
            taps="$taps $2" ;;
        --cdrom) cdrom=$(image "$2") ;;
        --disk)
            path=$(image "$2")
            [ -w "$path" ] || fail "Read-only disk $path"
            count=$((count+1))
            case $count in
                1) d1=$path ;; 2) d2=$path ;; 3) d3=$path ;; 4) d4=$path ;;
                *) fail 'At most four disks' ;;
            esac ;;
        *) fail "Unknown option $1" ;;
    esac
    shift 2
done
[ "$count" -gt 0 ] || fail 'Supply --disk FILE'
case "$name" in ''|*[!A-Za-z0-9._-]*) fail 'Invalid name';; esac
case "$cpus" in [1-8]) ;; *) fail 'Use 1 to 8 CPUs';; esac
case "$ram" in ''|0*|*[!0-9]*) fail 'Invalid RAM size';; esac
# Auto-select the native target. TCG can explicitly select either target.
host=$(uname -m)
case "$host" in x86_64) host=amd64 ;; aarch64) host=arm64 ;; esac
arch=${arch:-$host}
case "$arch" in amd64) target=x86_64 ;; arm64) target=aarch64 ;; *) fail 'Choose amd64 or arm64' ;; esac
if [ "$accel" != tcg ]; then
    [ "$arch" = "$host" ] || fail 'VMM requires the native CPU architecture'
    limit=$(sysctl -n hw.vmm.maxcpu) || fail 'Load vmm first'
    [ "$cpus" -le "$limit" ] || fail "Host limit $limit"
fi
qemu=${QEMU_BIN:-"$root/build/qemu-system-$target"}
[ -x "$qemu" ] || fail "Missing QEMU executable: $qemu"
if [ "$arch" = arm64 ]; then
    # Until the native VMM backend has passed ARM64 validation, use TCG.
    [ "$accel" = tcg ] || fail 'ARM64 VMM backend is not part of this launcher update; use explicit --accel tcg'
    [ -n "$vars" ] || fail 'ARM64 requires UEFI'
    [ -z "$gpu" ] || fail 'GPU passthrough is AMD64-only'
    machine=virt,gic-version=3
    cpu=cortex-a57
    blk=virtio-blk-device
    net=virtio-net-device
    vserial=virtio-serial-device
else
    machine=pc,hpet=off
    cpu=qemu64
    blk=virtio-blk-pci
    net=virtio-net-pci
    vserial=virtio-serial-pci
fi
bios=bios.bin
if [ "$cpus" -eq 1 ]; then bios=bios-up.bin; fi
export QEMU_BHYVE_RESET=1
unset QEMU_VMM_READER QEMU_VMM_MODE QEMU_VMM_NOTIFY QEMU_VMM_GROUP QEMU_VMM_RX_FLAGS
set -- -name "$name" -L "$root/sources/qemu-11.1.4/pc-bios" \
    -accel "$accel" -machine "$machine" -cpu "$cpu" -m "$ram" \
    -smp "$cpus,sockets=1,cores=$cpus,threads=1" -nodefaults
if [ "$arch" = amd64 ] && [ "$accel" != tcg ]; then
    set -- "$@" -global bhyve-apic.vapic=off
fi
if [ -n "$uuid" ]; then
    printf '%s\n' "$uuid" | grep -Eq '^[0-9a-fA-F]{8}(-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}$' || fail 'Invalid UUID'
    set -- "$@" -uuid "$uuid"
fi
if [ -n "$runtime" ]; then
    case "$runtime" in /*) ;; *) fail 'Runtime directory must be absolute' ;; esac
    case "$runtime" in *,*) fail 'Comma in runtime directory' ;; esac
    [ -d "$runtime" ] || fail 'Runtime directory missing'
    # Separate terminal data, monitor, QMP, and host diagnostics.
    set -- "$@" -chardev "socket,id=console,path=$runtime/console.sock,server=on,wait=off,logfile=$runtime/serial.log,logappend=on" \
        -serial chardev:console -qmp "unix:$runtime/qmp.sock,server=on,wait=off" \
        -monitor "unix:$runtime/monitor.sock,server=on,wait=off"
    if [ "$agent" -eq 1 ]; then
        set -- "$@" -chardev "socket,id=qga,path=$runtime/agent.sock,server=on,wait=off" \
            -device "$vserial" -device virtserialport,chardev=qga,name=org.qemu.guest_agent.0
    fi
else
    [ "$agent" -eq 0 ] || fail 'Guest agent requires --runtime'
    set -- "$@" -monitor none -serial stdio
fi
if [ -n "$vars" ]; then
    case "$vars" in *,*|-*) fail 'Invalid EFI variable path' ;; esac
    if [ "$arch" = arm64 ]; then
        template=${firmware_template:-$root/firmware/aarch64-vars.fd}
        code=${firmware_code:-$root/firmware/aarch64-code.fd}
    else
        template=${firmware_template:-$root/firmware/i386-vars.fd}
        code=${firmware_code:-$root/firmware/x86_64-code.fd}
    fi
    [ -s "$code" ] && [ -s "$template" ] || fail 'Missing EDK II firmware'
    if [ ! -e "$vars" ]; then
        # Publish only a complete private store. Never replace an existing one.
        tmp=$(mktemp "${vars}.XXXXXX")
        trap 'rm -f "$tmp"' EXIT
        cat "$template" > "$tmp"
        ln "$tmp" "$vars"
        rm "$tmp"
        trap - EXIT
    fi
    [ -f "$vars" ] && [ -w "$vars" ] && [ ! -L "$vars" ] &&
        [ ! "$vars" -ef "$template" ] &&
        [ "$(wc -c < "$vars")" -eq "$(wc -c < "$template")" ] ||
        fail 'Invalid EFI variable store'
    set -- "$@" -drive "if=pflash,unit=0,format=raw,readonly=on,file=$code" \
        -drive "if=pflash,unit=1,format=raw,file=$vars"
else
    set -- "$@" -bios "$root/firmware/$bios"
fi
if [ -n "$gpu" ]; then
    [ -n "$vars" ] || fail 'GPU requires --uefi VARS.fd'
    [ "$accel" != tcg ] || fail 'GPU passthrough requires VMM' 
    printf '%s\n' "$gpu" | grep -Eq '^[1-9][0-9]{0,2}/[0-9]{1,2}/[0-7]$' ||
        fail 'Expected a secondary GPU in decimal bus/slot/function format'
    export QEMU_VMM_GPU="$gpu" QEMU_BHYVE_RESET=0
    set -- "$@" -device vmm-gpu -no-reboot
fi
case "$console" in
    serial) set -- "$@" -display none ;;
    vnc) [ "$arch" = amd64 ] || fail "Choose serial on ARM64"; set -- "$@" -device VGA,rombar=0 -display none -vnc 127.0.0.1:1 ;;
    *) fail 'Choose serial or vnc' ;;
esac
case "$boot" in
    disk) ;;
    cdrom) [ -n "$cdrom" ] || fail 'Missing ISO' ;;
    installer) [ -n "$installer" ] || fail 'Missing installer disk' ;;
    *) fail 'Choose disk, cdrom or installer' ;;
esac
if [ -n "$runtime" ] && [ "$boot" != disk ]; then
    set -- "$@" -no-reboot
fi
[ -z "$installer" ] || [ "$boot" = installer ] || fail 'Installer disk only in installer mode'
[ -z "$installer" ] || [ -z "$cdrom" ] || fail 'Choose only one installation medium'
# Keep the original one-time CD boot override for direct AMD64 users.
indexed=1
if [ "$arch" = amd64 ] && [ -z "$runtime" ] && [ "$boot" != installer ]; then
    indexed=0
    case "$boot" in
        disk) set -- "$@" -boot order=c ;;
        cdrom) set -- "$@" -boot order=c,once=d ;;
    esac
fi
# The Debian EFI shell needs the installer FAT filesystem first.
if [ -n "$installer" ]; then
    set -- "$@" -drive "file=$installer,if=none,id=install,format=raw,readonly=on" \
        -device "$blk,drive=install,bootindex=0"
fi
i=0
for disk in "$d1" "${d2:-}" "${d3:-}" "${d4:-}"; do
    [ -n "$disk" ] || continue
    [ -z "$installer" ] || [ ! "$disk" -ef "$installer" ] || fail 'Installer and target disk are identical'
    [ -z "$cdrom" ] || [ ! "$disk" -ef "$cdrom" ] || fail 'ISO and target disk are identical'
    i=$((i+1))
    diskdev="$blk,drive=d$i"
    [ "$indexed" -eq 0 ] || diskdev="$diskdev,bootindex=$i"
    set -- "$@" -drive "file=$disk,if=none,id=d$i,format=raw" -device "$diskdev"
done
if [ -n "$cdrom" ]; then
    set -- "$@" -drive "file=$cdrom,if=none,id=cd,format=raw,media=cdrom,readonly=on"
    cdindex=99
    [ "$boot" != cdrom ] || cdindex=0
    if [ "$arch" = arm64 ]; then
        set -- "$@" -device virtio-scsi-device,id=scsi -device "scsi-cd,drive=cd,bootindex=$cdindex"
    else
        cddev=ide-cd,drive=cd
        [ "$indexed" -eq 0 ] || cddev="$cddev,bootindex=$cdindex"
        set -- "$@" -device "$cddev"
    fi
fi
if [ -n "$taps" ]; then
    i=0
    for spec in $taps; do
        tap=${spec%%@*}
        ifconfig "$tap" | awk 'NR==1 {for(i=1;i<NF;i++) if($i=="mtu" && $(i+1)==1500) ok=1} END{exit !ok}' || fail "Need $tap MTU 1500"
        nic="$net,netdev=n$i"
        if [ "$arch" = amd64 ] && [ "$accel" != tcg ]; then
            export QEMU_VMM_READER=spsc QEMU_VMM_MODE=auto QEMU_VMM_RX_FLAGS=3
            nic=$nic,romfile=,host_mtu=1500,mrg_rxbuf=on,rx_queue_size=1024
            nic=$nic,csum=off,guest_csum=off,gso=off,x-txburst=16,tx_queue_size=256,tx=timer,x-txtimer=25000
        fi
        if [ "$tap" != "$spec" ]; then nic="$nic,mac=${spec#*@}"; fi
        set -- "$@" -netdev "tap,id=n$i,ifname=$tap,script=no,downscript=no,vnet_hdr=off" -device "$nic"
        i=$((i+1))
    done
else
    set -- "$@" -nic none
fi
if [ "$usb_count" -gt 0 ]; then
    set -- "$@" -device qemu-xhci,id=xhci
    i=0
    for selector in $usb; do
        i=$((i+1))
        ids=${selector##*@}
        dev="usb-host,id=hostusb$i,bus=xhci.0,strict-match=on"
        dev="$dev,vendorid=0x${ids%:*},productid=0x${ids#*:}"
        if [ "$selector" != "$ids" ]; then
            bus=${selector%@*}
            bus=${bus#ugen}
            dev="$dev,hostbus=${bus%.*},hostaddr=${bus#*.}"
        fi
        set -- "$@" -device "$dev"
    done
fi
exec "$qemu" "$@"
