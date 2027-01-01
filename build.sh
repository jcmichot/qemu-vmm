#!/bin/sh
# Build outside the patched sources. Never install kernel modules.
set -eu
cd "$(dirname "$0")"
[ "$(uname -s)-$(uname -m)" = FreeBSD-amd64 ] || {
    echo 'FreeBSD amd64 required' >&2
    exit 1
}
src=${QEMU_SRC:-"$PWD/sources/qemu-11.1.4"}
src=$(realpath "$src")
mkdir -p "${BUILD_DIR:-build}"
cd "${BUILD_DIR:-build}"
if [ ! -f build.ninja ]; then
    # Some FreeBSD repositories install a versioned Python executable only.
    python=${PYTHON:-}
    if [ -z "$python" ]; then
        for candidate in python3 python3.12 python3.13 python3.14 python3.11; do
            if command -v "$candidate" >/dev/null 2>&1; then
                python=$candidate
                break
            fi
        done
    fi
    [ -n "$python" ] && command -v "$python" >/dev/null 2>&1 || {
        echo 'Python 3 not found. Install python312 or set PYTHON.' >&2
        exit 1
    }
    python=$(command -v "$python")
    "$src/configure" --python="$python" --target-list=x86_64-softmmu --enable-bhyve \
        --disable-werror --disable-docs --without-default-features \
        --enable-system --enable-tcg --enable-pixman --enable-vnc --enable-libusb --disable-debug-info \
        --extra-cflags=-O2
fi
ninja -j "${JOBS:-4}" qemu-system-x86_64
./qemu-system-x86_64 -accel help | grep -w bhyve
./qemu-system-x86_64 -device usb-host,help 2>&1 | grep -F strict-match || {
    echo 'Missing USB support. Use a fresh build directory.' >&2
    exit 1
}
