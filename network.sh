#!/bin/sh
# Create a private bridge without attaching a physical interface.
set -eu
bridge=$(ifconfig bridge create)
tap=
cleanup() {
    if [ -n "$tap" ]; then ifconfig "$tap" destroy; fi
    ifconfig "$bridge" destroy
}
trap cleanup EXIT
tap=$(ifconfig tap create)
if [ "${TAP_QUEUE:-0}" != 0 ]; then
    "$(dirname "$0")/modules/tapq/tapqctl" "$tap" "$TAP_QUEUE"
fi
ifconfig "$bridge" addm "$tap" up
ifconfig "$tap" up
trap - EXIT
echo "Bridge $bridge, TAP $tap. Launch with --tap $tap"
