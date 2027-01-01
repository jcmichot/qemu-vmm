# Debian 13 guest

Use the Debian amd64 installer and the VNC command in README.md. See the
[SSH tunnel example](FREEBSD.md). The first VirtIO disk is usually /dev/vda.
Verify its capacity before partitioning. Install GRUB for BIOS boot on the
virtual disk. Remove the ISO argument after installation.

For serial boot, edit /etc/default/grub inside Debian and preserve any
existing kernel parameters. Use the following settings for a new guest:

    GRUB_TERMINAL="serial"
    GRUB_SERIAL_COMMAND="serial --unit=0 --speed=115200"
    GRUB_CMDLINE_LINUX="console=ttyS0,115200n8"

Run as root inside Debian:

    update-grub
    systemctl enable serial-getty@ttyS0.service
    poweroff

Start again from the FreeBSD host:

    sh vm.sh --name debian13 --cpus 4 --memory 2048 --disk debian13.raw --tap tap0

Omit the TAP option if networking is not needed. Verify with nproc, lsblk
and ip link inside the guest.
