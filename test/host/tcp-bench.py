#!/usr/bin/env python3
"""原始 TCP 吞吐量，test/windows/tcp-bench.ps1 的宿主机一端。

用法：python3 -I tcp-bench.py HOST PORT STREAMS send|recv SECONDS
  send：宿主机在每条流上发送 SECONDS 秒，然后关闭（板子 -Mode recv）
  recv：宿主机一直接收到板子关闭为止（板子 -Mode send）
开发板端经 SSH 启动，因此连接会重试。
"""
import socket
import sys
import threading
import time

if len(sys.argv) != 6:
    sys.exit("usage: python3 -I tcp-bench.py <HOST> <PORT> <STREAMS> <send|recv> <SECONDS>")
host = sys.argv[1]
port = int(sys.argv[2])
streams = int(sys.argv[3])
mode = sys.argv[4]
seconds = float(sys.argv[5])
if mode not in ("send", "recv"):
    sys.exit("ERROR: mode must be 'send' or 'recv' (got %r)" % (mode,))
if port <= 0 or port > 65535:
    sys.exit("ERROR: port must be in 1..65535 (got %d)" % port)
if streams <= 0:
    sys.exit("ERROR: streams must be > 0 (got %d)" % streams)
if seconds <= 0:
    sys.exit("ERROR: seconds must be > 0 (got %s)" % seconds)

socks = []
for i in range(streams):
    for attempt in range(150):
        try:
            s = socket.create_connection((host, port), timeout=5)
            break
        except OSError:
            time.sleep(0.2)
    else:
        sys.exit("could not connect stream %d" % i)
    s.settimeout(None)
    socks.append(s)

total = [0] * streams
buf = bytearray(1 << 20)
t0 = time.perf_counter()
deadline = t0 + seconds


def worker(k):
    s = socks[k]
    n = 0
    if mode == "send":
        view = memoryview(buf)
        while time.perf_counter() < deadline:
            n += s.send(view)
        s.shutdown(socket.SHUT_WR)
        while s.recv(65536):
            pass
    else:
        while True:
            r = s.recv_into(buf)
            if not r:
                break
            n += r
    s.close()
    total[k] = n


ths = [threading.Thread(target=worker, args=(k,)) for k in range(streams)]
for t in ths:
    t.start()
for t in ths:
    t.join()
dt = time.perf_counter() - t0
b = sum(total)
if dt > 0:
    print("host %s, %d streams: %.0f MB in %.1f s = %.1f MB/s (%.0f Mbit/s)" %
          (mode, streams, b / 2**20, dt, b / 2**20 / dt, b * 8 / 1e6 / dt))
else:
    print("host %s, %d streams: %.0f MB in 0.0 s (elapsed time too short)" % (mode, streams, b / 2**20))
