# Serial manager validation

## Completed

* Existing AMD64 launcher tests: BIOS/UEFI, persistent EFI variable
  stores, VGA option ROM workaround, explicit GPU and USB selectors,
  invalid device selectors. PASS.
* New argument tests: multiple disks and TAPs, fixed MAC, isolated
  sockets, read-only installer disk, boot priority, removal of
  installation media on normal start, optional guest agent, AMD64
  acceleration retained, ARM64 TCG command construction. PASS.
* Real detached-manager test inside FreeBSD 15.2-RELEASE amd64:
  QEMU 11.1.4 (an existing earlier FreeBSD port build used to test
  the new launch scripts) with TCG, and a separate run with bhyve
  using the stock FreeBSD 15.2 VMM. Both passed:
  - duplicate start rejected;
  - two real pseudoterminal attachments;
  - Ctrl-C received by the actual guest serial echo code;
  - Ctrl-O detached only the serial client;
  - QMP continued reporting running after each detachment;
  - explicit QMP quit ended the VM;
  - serial log preserved.

The VMM run used an AMD SVM-capable, previously adapted TCG outer
hypervisor. The unmodified outer QEMU 10.0.13 did not expose SVM NRIP,
so the stock FreeBSD VMM could not initialize with that outer
hypervisor. No modification to FreeBSD's vmm.ko was made.

```text
FreeBSD 15.2-RELEASE releng/15.2-n286809-188a89823921 GENERIC amd64
SHA256 (/boot/kernel/vmm.ko) = 32347bfc5ef54892ac5974a6390807e0cf6e4c5cc445d320d81e39a9b8454aa3
hw.vmm.maxcpu: 2
QEMU emulator version 11.1.4
VM started (PID 33); logs: /tmp/qvm-2any0zxn/test
running (PID 33)
running (PID 33)
running (PID 33)
PASS: Ctrl-C received by guest; two detach/reconnect cycles; VM stays running.
PASS: explicit forced shutdown and separate persistent serial log.
MANAGER_RESULT=0
```

The tests used a disposable 1-vCPU serial echo guest, not a complete
FreeBSD or Debian installer. The launcher overlay does not change any
QEMU source, firmware, kernel module, or compiled binary.

## Remaining

FreeBSD 14.5 native execution of the new manager, complete FreeBSD and
Debian 13 installation sessions, actual guest-agent shutdown, physical
Intel VT-x and ARM64 boards, ARM64 installer preparation and the ARM64
QEMU-VMM accelerator remain unvalidated for this launcher update.
The separate ARM64 stock VMM probe is documented in ARM64-STATUS.md.
