# TAP networking

As root, run `sh network.sh` to create a private bridge and one TAP. Use
the returned TAP name with --tap. This creates no route, address or DHCP
service. For example, on an unused isolated subnet, replace the example
names with those printed on the host:

    ifconfig bridge0 inet 192.0.2.1/24
    sh vm.sh --disk debian13.raw --tap tap0

Inside Debian, substitute the actual NIC name from ip link:

    ip link set enp0s2 up
    ip address add 192.0.2.2/24 dev enp0s2
    ping 192.0.2.1

For LAN access attach a dedicated TAP to an existing managed bridge. The
launcher does not reconfigure physical interfaces. Use MTU 1500 and one
guest per TAP. Stop the VM before removing only the interfaces you created:

    ifconfig bridge0 deletem tap0
    ifconfig tap0 destroy
    ifconfig bridge0 destroy

## Optional TAP queue

With matching kernel sources and a supported host, build locally:

    sh modules/tapq/build.sh
    kldload ./modules/tapq/tapq.ko
    TAP_QUEUE=1024 sh network.sh

To inspect an existing interface run `modules/tapq/tapqctl tap0`. Set the
queue before bringing the TAP up. The module refuses active interfaces.
This does not change net.link.ifqmaxlen. The default launcher works without
the module, but shallow queues can drop large bursts.

## Optional accelerator

The experimental qemu_accel module provides a shared event interface. Its
build target is FreeBSD 15.2 GENERIC amd64 with VIMAGE. Use matching kernel
sources and review the module before testing it on a disposable host.

    make -C modules/qemu_accel
    kldload ./modules/qemu_accel/qemu_accel.ko

If make uses a separate object directory, use the actual module path from
`make -C modules/qemu_accel -V .OBJDIR`. Only --qemu-accel requests event
accounting. The launcher continues to use TAP for networking. The optional
module is not required for TAP queue management or the default accelerator.
