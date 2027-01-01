# Release 0.12.1-beta

This private AMD64 source release consolidates the 0.12-beta accelerator
and device patches with the detached serial VM manager, per-VM examples,
and installation guides. No QEMU C source, firmware, or kernel-module
source has been changed from the 0.12-beta base. Only the packaging,
build/installation scripts, launch scripts and documentation are updated.

## Scope

- FreeBSD 14.5 and 15.2 AMD64, stock vmm.ko and libvmmapi.
- QEMU 11.1.4 with the cumulative FreeBSD VMM patch and complete target
  source tree, including TCG fallback, BIOS and UEFI firmware.
- Serial installation actions for FreeBSD and Debian 13, detached
  operation, QMP lifecycle management and private guest logs.
- One to four raw disks; dedicated TAPs, existing bridges, optional
  individual USB device assignment through libusb and experimental
  secondary PCI GPU assignment.
- The additional qemu_accel.ko and TAP queue module remain optional.
  Neither is loaded by the normal installation procedure.
- ARM64 VMM proof-of-concept probe and TCG launcher options only; the
  native ARM64 QEMU-VMM accelerator is not implemented.

The source archive is for testing, not a production-stability guarantee.
See [base validation](docs/VALIDATION.md),
[serial validation](docs/SERIAL-VALIDATION.md) and
[ARM64 status](docs/ARM64-STATUS.md).

USB validation uses synthetic keyboard and mouse devices, not a physical
UPS or YubiKey. GPU assignment has only negative-test coverage, not
physical rendering. On Intel N97 and Intel i7 hosts, first validate
ordinary installer boots and networking with no hardware assignment.

See [INSTALL.md](INSTALL.md) for a fresh installation and the README for
the rationale of using QEMU with FreeBSD's native VMM.

## Release verification

The base source archive SHA256 was verified before consolidation.
All 12,722 files and symbolic links in sources/, firmware/, patches/
and modules/ were matched to the base archive, after removing generated
Python caches and the Meson lock. No C changes were introduced.

For this release, the shell syntax, launcher argument tests, Python
source parsing, and staging the runtime installation with DESTDIR passed.
The native build script's Python selection and configure option
construction were also exercised with a command-capture stub.

The QEMU system emulator was cross-compiled at -O2 using Clang 19 and
the official FreeBSD 15.2 AMD64 base libraries and headers, with
libvmmapi, libusb, TCG, VNC and Pixman enabled. The 1,651-target Ninja
build completed. The executable was then run on FreeBSD 15.2 inside
the previously adapted SVM-capable TCG laboratory. The physical hosts
are not accessible from this lab; direct compilation and execution on
Intel N97 and i7 hardware must be verified there. The FreeBSD 14.5
cross-build/USB results in the base validation document are from the
unchanged 0.12-beta code at -O0, not a new native -O2 build.

| FreeBSD 15.2 nested run of the -O2 binary | Result |
| --- | --- |
| Device and accelerator smoke test | PASS |
| Stock VMM reset and shutdown, 1 vCPU | PASS |
| Stock VMM reset and shutdown, 2 vCPUs | PASS |
| Detached serial manager, reconnect, Ctrl-C / Ctrl-O, duplicate-start rejection | PASS |
| Explicit QMP shutdown and log preservation | PASS |
| SHA256 of /boot/kernel/vmm.ko before and after | Identical |

See [the actual test output](docs/validation/0.12.1-15.2-O2.log).
The test reset and console guests contain small disposable boot sectors,
not complete OS installations. Four-vCPU UEFI installer runs and actual
device assignment on the Intel hosts are not implied by these results.
