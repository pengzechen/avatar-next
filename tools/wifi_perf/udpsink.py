#!/usr/bin/env python3
"""Host-side UDP sink: counts bytes received from the board (TX test)."""
import socket
import sys
import time

port = int(sys.argv[1]) if len(sys.argv) > 1 else 9999
secs = float(sys.argv[2]) if len(sys.argv) > 2 else 10.0

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("0.0.0.0", port))
s.settimeout(0.5)
pkts = 0
nbytes = 0
t0 = time.time()
while time.time() - t0 < secs:
    try:
        d, _ = s.recvfrom(4096)
        pkts += 1
        nbytes += len(d)
    except socket.timeout:
        pass
dt = time.time() - t0
print("rx %d pkts %d bytes in %.2fs: %.2f MB/s %.1f Mbps %.0f pps"
      % (pkts, nbytes, dt, nbytes / dt / 1048576.0, nbytes * 8.0 / dt / 1e6, pkts / dt))
