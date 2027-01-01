#!/bin/sh
# Read-only inventory. No driver changes, module loads or firmware writes.
set -eu
freebsd-version -kru
sysctl hw.model
pciconf -lvcb | awk '/^[^[:space:]]/ {show=($0 ~ /class=0x03|class=0x0403|^ppt/)} show'
dmesg | grep -Ei 'DMAR|IOMMU|VT-d|vgapci|drmn|ppt[0-9]|efifb' || :
kenv pptdevs 2>/dev/null || :
kldstat | grep -Ei 'vmm|drm|i915|ppt' || :
