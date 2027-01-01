#!/bin/sh
# Use only the temporary TAPs created here. No bridge or addressing.
set -eu
cd "$(dirname "$0")"
a= b=
cleanup() {
    if [ -n "$a" ]; then ifconfig "$a" destroy; fi
    if [ -n "$b" ]; then ifconfig "$b" destroy; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
a=$(ifconfig tap create)
b=$(ifconfig tap create)
before=$(./tapqctl "$b")
for q in 50 128 256 512 1024; do
    ./tapqctl "$a" "$q"
    actual=$(./tapqctl "$a" | awk '{print $3}')
    test "$actual" = "$q"
    test "$before" = "$(./tapqctl "$b")"
done
ifconfig "$a" up
if ./tapqctl "$a" 50 2>/dev/null; then exit 1; fi
test "$(./tapqctl "$a" | awk '{print $3}')" = 1024
echo "PASS $a, $b unchanged, update refused on active TAP"
