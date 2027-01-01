#!/bin/sh
# Run in the Debian guest against an existing iperf3 server on an isolated LAN.
set -eu
host=${1:?Supply the iperf3 server address}
for streams in 4 8; do
    for direction in tx rx; do
        echo "Testing $streams streams $direction"
        set -- -c "$host" -P "$streams" -t 12 -l 128K -b "$((1000 / streams))M"
        if [ "$direction" = rx ]; then set -- "$@" -R; fi
        iperf3 "$@"
    done
done
