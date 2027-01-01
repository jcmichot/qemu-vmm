# Network measurements

Historical single run on a FreeBSD 14.5-p5 Intel N97 host with Debian 13,
4 vCPUs, a local TAP and bridge, queue depth 1024, 8 TCP streams and
128 KiB writes. Each direction was capped at 1 Gbit/s aggregate and tested
separately. The p95 is ping latency during traffic.

| Metric | Port with grouped publication and direct copy | Native bhyve |
| --- | ---: | ---: |
| Guest TX, MB/s | 124.95 | 125.07 |
| Guest RX, MB/s | 125.03 | 124.94 |
| Host CPU TX | 33.66% | 43.23% |
| Host CPU RX | 31.91% | 23.53% |
| TX p95, ms | 2.981 | 1.957 |
| RX p95, ms | 2.688 | 2.381 |

Both completed this run without TAP drops or TCP retransmissions. A separate
instrumented 8-stream RX run recorded 17 drops and 17 retransmissions with
the same policy. These figures are neither a guarantee nor measurements
of the repackaged binary. They describe a local virtual network.

For a simple throughput check, start iperf3 -s on the isolated host address
and run sh tests/network.sh 192.0.2.1 inside Debian with iperf3 installed.
The script runs four 12-second transfers. CPU and latency collection are
separate. Use identical queue depth and stream counts for comparisons.
