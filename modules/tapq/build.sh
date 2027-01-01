#!/bin/sh
# Build locally without installing or loading the kernel module.
set -eu
cd "$(dirname "$0")"
case "$(uname -m):$(uname -r)" in
    amd64:14.5-*|amd64:15.2-*) ;;
    *) echo "Requires FreeBSD 14.5 or 15.2 amd64" >&2; exit 1 ;;
esac
sys=${SYSDIR:-/usr/src/sys}
test -f "$sys/net/if_private.h" || { echo "Kernel sources required in $sys" >&2; exit 1; }
version=$(awk '$1=="#define" && $2=="__FreeBSD_version" {print $3;exit}' "$sys/sys/param.h")
test "$version" = "$(sysctl -n kern.osreldate)" || {
    echo 'Kernel source version mismatch' >&2
    exit 1
}
make SYSDIR="$sys" clean
make SYSDIR="$sys" all
obj=$(make SYSDIR="$sys" -V .OBJDIR)
if [ "$obj" != "$PWD" ]; then cp "$obj/tapq.ko" ./; fi
cc -O2 -Wall -Wextra -o tapqctl ctl.c
sha256 tapq.ko tapqctl
