#!/bin/sh
# The boot sector modifies only the disposable disk inside this directory.
set -eu
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp tests/reset.raw "$work/boot.raw"
chmod u+w "$work/boot.raw"
echo 'Waiting for serial AB and guest shutdown, timeout 60 seconds'
timeout 60 sh vm.sh --disk "$work/boot.raw" --cpus "${1:-1}" --memory 512 > "$work/log"
grep -q AB "$work/log"
echo 'PASS reset'
