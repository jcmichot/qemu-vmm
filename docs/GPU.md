# Experimental UEFI and secondary GPU assignment

This is a hardware validation build. Only use trusted guests on a disposable
host with a separate console. No direct GPU or UEFI boot has been validated
on hardware. The emulator remains QEMU with -accel bhyve. No external
bhyve process, kernel patch or qemu_accel module is required.

## First boot without a GPU

Run from the distribution directory after building. Provide your own
installer ISO. Choose a new disk and variable store for each guest.

```sh
sh tests/launcher.sh
sh tests/gpu-audit.sh
test ! -e debian-efi.raw && truncate -s 32G debian-efi.raw
sh vm.sh --disk debian-efi.raw --uefi debian-vars.fd --cpus 4 --memory 4096 \
  --console vnc --cdrom /path/to/debian-13-amd64-netinst.iso --boot cdrom
```

Connect to loopback VNC port 5901. For FreeBSD use its amd64 disc1 ISO
and different filenames. Install an EFI bootloader with an EFI system
partition. The BIOS instructions elsewhere apply only to legacy installations.
Reboot without the CD arguments. Back up the variables alongside the disk
when powered off. Secure Boot is outside this release. Firmware images
come from QEMU pc-bios/edk2-x86_64-code.fd.bz2 and edk2-i386-vars.fd.bz2.
See sources/qemu-11.1.4/pc-bios/edk2-licenses.txt.

## Secondary GPU only

Confirm IOMMU and interrupt remapping, PCI isolation, reset support and
an independent host console first. Review all functions sharing the card
and any upstream bridges. Never detach a live host display. Reserve the
whole dedicated slot for ppt before boot. An example for a verified card
with display and audio functions at 1/0/0 and 1/0/1 is shown below.
Merge with existing /boot/loader.conf entries only after checking addresses.

```
vmm_load="YES"
pptdevs="1/0/0 1/0/1"
```

After restarting the host confirm both functions have ppt drivers.
Only the GPU function will be assigned. Keep the second function unused.
Remove only the added reservations and reboot to restore host ownership.

```sh
sh tests/gpu-audit.sh
./build/qemu-system-x86_64 -device help | grep vmm-gpu
sh vm.sh --disk debian-efi.raw --uefi debian-vars.fd --cpus 4 --memory 4096 \
  --console vnc --gpu 1/0/0
```

Check lspci -nnk and /proc/interrupts in Debian, or pciconf -lv and
vmstat -i in FreeBSD. Verify driver binding, interrupt delivery and actual
rendering separately. VNC displays the virtual VGA adapter only.

The prototype uses wired RAM, a virtual PCI configuration header, complete
memory BAR mappings and a single MSI vector. It rejects MSI-X devices.
It does not expose PCIe extended capabilities, port BARs, INTx, audio,
VBIOS, primary display output, migration or in-place GPU reboot. Some
drivers will fail to initialize. Stop and restart the process after shutdown.
Use a working host recovery path in case a card cannot reset.

## Intel N97

VT-x guest execution does not establish that DMA remapping is operational.
Check the firmware DMAR tables, reserved DMA regions, host framebuffer
and i915 ownership. The integrated controller typically shares system RAM
and depends on firmware tables. Investigate stolen memory reservation,
GTT, ASLS/OpRegion, VBT, display routing and reset semantics before any
assignment. The conventional PCI implementation cannot reproduce those
resources. Bus zero is blocked. Do not reserve the N97 integrated display
for ppt with this build. No mediated or shared GPU support is provided.

## Assignment lifecycle

QEMU checks the display class, host fallback display, whole-slot ppt
ownership, capability chain, MSI and memory BAR layout before calling
vm_assign_pptdev. It rechecks ownership at assignment. It attempts to
disable bus mastering and active MSI before unassignment on normal exit.
These checks cannot establish reset safety, DMA isolation or successful
driver initialization. Treat a teardown error as a reason to stop further
tests until the host state has been checked.
