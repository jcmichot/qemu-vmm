# ARM64 VMM status

The ARM64 work is independent of the launcher update. AMD64 remains
the supported QEMU-VMM backend. No ARMv7 work is planned.

An unmodified FreeBSD 15.2-RELEASE ARM64 kernel and matching vmm.ko
were booted in QEMU 10.0.13 TCG using a Cortex-A72 virtual CPU, EL2
(`virtualization=on`) and GICv3. The host detected a virtual GICv3 and
reported hw.vmm.maxcpu=2. A small userspace test linked against the
official libvmmapi successfully created a nested VM, mapped RAM,
executed AArch64 instructions and received the HVC exit:

```text
ARM64 VM_RUN exit=8 PC=0x100000008 x0=0x5a
PASS stock ARM64 VMM
```

Source: [tests/arm64-vmm-probe.c](../tests/arm64-vmm-probe.c).
To repeat on an ARM64 FreeBSD 15.2 host with EL2 and GICv3:

```sh
kldstat -m vmm >/dev/null 2>&1 || kldload vmm
cc -Wall -O2 tests/arm64-vmm-probe.c -lvmmapi -o /tmp/arm64-vmm-probe
/tmp/arm64-vmm-probe
```

This establishes that the stock ARM64 VMM interface is usable in the
nested TCG lab. It is not a QEMU-VMM ARM64 accelerator implementation.
CPU state synchronization, PSCI/SMP startup, GIC interrupts, MMIO,
RAM mapping and firmware integration still need implementation and
guest OS validation. No physical ARM board, GPU, YubiKey or UPS was
tested by this probe. No changes were made to vmm.ko. Do not select
ARM64 bhyve in the launcher yet.
