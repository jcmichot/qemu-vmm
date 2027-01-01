#!/bin/sh
# Check both installer modes, native AMD64 options, and ARM64 TCG options.
set -eu
cd "$(dirname "$0")/.."
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
mkdir "$t/build" "$t/run"
cp vm.sh qemu-vm.sh qemu-vm-control.py "$t/"
ln -s "$PWD/firmware" "$t/firmware"
cd "$t"
# The controller mock runs the assembled command without opening a socket.
cat > python-test <<'MOCK'
#!/bin/sh
shift 3
[ "$1" = -- ] && shift
exec "$@"
MOCK
printf '#!/bin/sh\necho 4\n' > sysctl
printf '#!/bin/sh\necho "$1: flags=1<UP> mtu 1500"\n' > ifconfig
printf '#!/bin/sh\necho amd64\n' > uname
cat > build/qemu-system-x86_64 <<'MOCK'
#!/bin/sh
printf '%s\n' "$@"
MOCK
cp build/qemu-system-x86_64 build/qemu-system-aarch64
chmod +x python-test sysctl ifconfig uname build/*
export PATH="$PWD:$PATH"
mkdir "$t/run/guest"
touch disk.raw data.raw freebsd.iso debian.raw
cat > cfg <<EOF
NAME=guest
CPUS=4
MEMORY=2048
RUNTIME_ROOT=$t/run
DISK1=$t/disk.raw
DISK2=$t/data.raw
TAPS="tap0@02:00:00:00:00:01 tap1@02:00:00:00:00:02"
FREEBSD_ISO=$t/freebsd.iso
DEBIAN_INSTALLER=$t/debian.raw
UEFI_VARS=$t/vars.fd
PYTHON=$t/python-test
INSTALL_ATTACH=no
EOF
sh qemu-vm.sh -c cfg freebsdinstall > log
grep -qx 'ide-cd,drive=cd,bootindex=0' log
grep -q 'qmp.sock,server=on,wait=off' log
grep -q 'console.sock,server=on,wait=off,logfile=' log
grep -q 'virtserialport,chardev=qga,name=org.qemu.guest_agent.0' log
grep -q 'netdev=n1.*mac=02:00:00:00:00:02' log
grep -qx -- '-no-reboot' log
grep -qx -- 'bhyve-apic.vapic=off' log
sh qemu-vm.sh -c cfg debianinstall > log
grep -q 'id=install,format=raw,readonly=on' log
grep -qx 'virtio-blk-pci,drive=install,bootindex=0' log
grep -qx 'virtio-blk-pci,drive=d1,bootindex=1' log
test "$(grep -n 'drive=install,bootindex' log | cut -d: -f1)" -lt "$(grep -n 'drive=d1,bootindex' log | cut -d: -f1)"
sh qemu-vm.sh -c cfg start > log
! grep -Eq 'id=cd|id=install|^-no-reboot$' log
echo 'PASS AMD64 installation/production, multiple TAPs, agent, logs, original acceleration'
# Native ARM VMM not advertised until the backend is implemented.
cat >> cfg <<EOF
ARCH=arm64
ACCEL=tcg
TAPS=
UEFI_VARS=$t/arm-vars.fd
FIRMWARE_CODE=$t/firmware/x86_64-code.fd
FIRMWARE_TEMPLATE=$t/firmware/i386-vars.fd
EOF
# The two mock firmware files validate argument construction, not ARM boot.
sh qemu-vm.sh -c cfg freebsdinstall > log
grep -qx 'virt,gic-version=3' log
grep -qx 'cortex-a57' log
grep -qx 'virtio-blk-device,drive=d1,bootindex=1' log
grep -qx 'scsi-cd,drive=cd,bootindex=0' log
! grep -q 'bhyve-apic' log
sh qemu-vm.sh -c cfg debianinstall > log
grep -qx 'virtio-blk-device,drive=install,bootindex=0' log
echo 'PASS ARM64 TCG argument construction (not native VMM)'
