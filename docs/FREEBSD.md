# FreeBSD guest

For an SSH-only installation, follow [the serial ISO procedure](../README.md#option-b--serial-installer-over-ssh). The helper requires xorriso on the host. For the original ISO, follow the VNC procedure below.

Use the amd64 disc1 ISO with the VNC command in README.md. Connect from
the workstation with an SSH tunnel to the FreeBSD host:

    ssh -N -L 5901:127.0.0.1:5901 user@host

Open a VNC viewer on local TCP port 5901. Select the VirtIO disk (usually
vtbd0) in the installer. Check its size before partitioning. Boot the
installed disk with the same command minus --cdrom and --boot cdrom.

For serial operation add these lines to the guest /boot/loader.conf:

    console="comconsole"
    comconsole_speed="115200"

Check the ttyu0 entry in /etc/ttys and enable a login terminal if needed.
After shutting the guest down, launch from the distribution directory:

    sh vm.sh --name freebsd --cpus 4 --memory 2048 --disk freebsd.raw

Check SMP and timers inside the guest:

    sysctl hw.ncpu kern.smp.active kern.timecounter.hardware
    vmstat -i

A prepared memstick image with serial boot enabled can also be started as
the first raw disk. Use a disposable copy. The installer medium and the
target disk must be distinct.
