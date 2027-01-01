# Execution model

The bhyve accelerator creates a VM through libvmmapi. Each virtual CPU has
a host thread. VM_RUN executes guest code using hardware virtualization.
QEMU handles userspace exits and device emulation. HLT interception lets
idle guests sleep. The firmware programs the PIT explicitly and the SMP
image also initializes AP interrupt state.

The FreeBSD TAP path uses a dedicated producer and a single consumer.
The consumer retains the ring slot through synchronous delivery. On the
split VirtIO ring the port fills each entry and defers the used index.
A queue change, a short batch, an error or callback completion forces a
flush. A contiguous guest buffer permits a direct payload copy. This does
not remove the copy into guest memory.

vm.sh sets QEMU_VMM_MODE=auto, QEMU_VMM_READER=spsc and QEMU_VMM_RX_FLAGS=3
for TAP. The bit mask selects grouped publication (1), direct copy (2)
and an experimental callback time budget (4). The default leaves bit 4 off.
The callback limit is 64 packets. The budget cannot guarantee a bound on
the actual duration of the global QEMU lock.
