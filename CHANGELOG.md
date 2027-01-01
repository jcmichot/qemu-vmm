# 0.12.1-beta

- Ship the detached serial manager and dedicated FreeBSD/Debian installer actions.
- Include per-VM UEFI, disks, TAPs, guest agent and explicit device selection.
- Add fresh-host installation and safe runtime operation documentation.
- Retain the AMD64 accelerator, cumulative patch, firmware and optional modules unchanged.
- Document the ARM64 VMM probe and TCG-only launcher support; no native ARM64 accelerator yet.

# 0.12-beta

- Add repeatable USB host selection and a shared virtual xHCI controller.
- Match a unique VID/PID or a specific FreeBSD address plus VID/PID.
- Suppress libusb resets for strictly selected devices and disable automatic replacement.
- Check secondary GPU capabilities and BAR layout before assignment. Report MSI and device release errors.
- Include USB launcher tests, a nested HID test and validation logs.

# 0.11-beta

- Share VMM device segments and decode real-mode VGA memory accesses.
- Route the VGA option ROM through fw_cfg and add a serial installer ISO helper.
- Optional EDK II pflash with persistent guest variables.
- Experimental secondary MSI GPU using FreeBSD ppt and VMM directly.
- Read-only inventory for Intel integrated graphics. Hardware validation pending.

# 0.10-beta

- FreeBSD amd64 bhyve accelerator for QEMU 11.1.4.
- Serial and loopback VNC launch modes with raw disks and ISO support.
- PIT and SMP firmware variants, guest reset test and source patches.
- Dedicated TAP reader, adaptive notifications and grouped split-ring updates.
- Optional per-interface queue sizing and experimental event accounting.
