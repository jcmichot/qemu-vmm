#!/bin/sh
# Verify launch arguments without accessing /dev/pci or running QEMU.
set -eu
cd "$(dirname "$0")/.."
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
mkdir "$t/build"
cp vm.sh "$t/"
ln -s "$PWD/firmware" "$t/firmware"
cd "$t"
printf '#!/bin/sh\necho 4\n' > sysctl
cat > build/qemu-system-x86_64 <<'MOCK'
#!/bin/sh
printf '%s\n' "$@" "gpu=${QEMU_VMM_GPU:-none}" "reset=$QEMU_BHYVE_RESET"
MOCK
chmod +x sysctl build/qemu-system-x86_64
export PATH="$PWD:$PATH"
touch guest.raw
run() { sh vm.sh --disk guest.raw "$@"; }
run --console vnc > log
grep -qx "VGA,rombar=0" log
run --console serial > log
grep -qx stdio log
if grep -q VGA log; then exit 1; fi
run > log
grep -qx -- '-bios' log
run --uefi vars.fd > log
grep -q 'unit=0,format=raw,readonly=on' log
grep -q 'unit=1,format=raw,file=vars.fd' log
cmp vars.fd firmware/i386-vars.fd
printf 'test' | dd of=vars.fd conv=notrunc 2>/dev/null
run --uefi vars.fd --gpu 1/0/0 > log
grep -qx 'vmm-gpu' log
grep -qx 'reset=0' log
grep -qx 'gpu=1/0/0' log
test "$(head -c 4 vars.fd)" = test
if run --gpu 1/0/0 2>/dev/null; then exit 1; fi
if run --uefi vars.fd --gpu 0/2/0 2>/dev/null; then exit 1; fi
echo 'PASS launch arguments and persistent variables'

# No USB defaults. Exact selectors must preserve bus zero.
run > log
if grep -q xhci log; then exit 1; fi
run --usb ugen0.2@051D:0002 --usb 1050:0407 --uefi vars.fd --gpu 1/0/0 > log
test "$(grep -c '^qemu-xhci,id=xhci$' log)" = 1
grep -qx 'usb-host,id=hostusb1,bus=xhci.0,strict-match=on,vendorid=0x051d,productid=0x0002,hostbus=0,hostaddr=2' log
grep -qx 'usb-host,id=hostusb2,bus=xhci.0,strict-match=on,vendorid=0x1050,productid=0x0407' log
grep -qx vmm-gpu log
run --usb ugen0.2@1050:0407 --usb ugen0.3@1050:0407 > log
reject() {
    if run "$@" >/dev/null 2>&1; then
        echo "Unexpected acceptance of $*" >&2
        exit 1
    fi
}
for bad in 0000:1234 1234:0000 1234:1234,id=x 123:0040 '1234:0001 ' \
    ugen0.0@1234:abcd ugen256.2@1234:abcd ugen0.128@1234:abcd; do
    reject --usb "$bad"
done
reject --usb 051d:0002 --usb 051D:0002
reject --usb ugen0.2@1050:0407 --usb 1050:0407
reject --usb ugen0.2@1050:0407 --usb ugen0.2@1234:1111
reject --usb 0001:1111 --usb 0002:1111 --usb 0003:1111 --usb 0004:1111 --usb 0005:1111
echo 'PASS individual USB selection and argument validation'
