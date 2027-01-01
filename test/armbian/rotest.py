#!/usr/bin/env python3
"""rotest.py：检查 EL1 写不了垫片设为只读的页：通过 /dev/mem 映射该地址，在子进程里
把在那里读到的 64 位值原样写回。垫片的 stage 2 映射为只读时，这次存储会触发异常（垫片注入中止），子进程被信号
杀死；如果子进程活下来，说明这页在 EL1 可写。即使那样，写回的是同一个值，内存也不变（固件卷里是 EL2 代码）。
警告：若目标硬件或 EL2 配置将该异常投递为不可恢复的同步外部中止，可能触发内核 panic，建议接串口后运行。
发现任一地址未拦截写入（NOT blocked）时以退出码 1 结束。
用法（root）：python3 -I rotest.py [地址...]   （默认 0x080000B0：垫片状态；0x00300000：固件卷）"""
import mmap
import os
import signal
import struct
import sys

addrs = [int(a, 0) for a in sys.argv[1:]] or [0x080000B0, 0x00300000]
try:
    fd = os.open("/dev/mem", os.O_RDWR | os.O_SYNC)
except OSError as e:
    sys.exit("can't open /dev/mem: %s" % e)

failed = 0
try:
    for addr in addrs:
        page = addr & ~0xFFF
        m = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=page)
        try:
            before = struct.unpack_from("<Q", m, addr - page)[0]
            pid = os.fork()
            if pid == 0:
                struct.pack_into("<Q", m, addr - page, before)
                os._exit(0)
            _, status = os.waitpid(pid, 0)
            after = struct.unpack_from("<Q", m, addr - page)[0]
            if os.WIFSIGNALED(status):
                print("write to 0x%x: child killed by %s; value 0x%x before, 0x%x after" % (
                    addr, signal.Signals(os.WTERMSIG(status)).name, before, after))
            else:
                failed += 1
                print("write to 0x%x: NOT blocked (child exit %d); value 0x%x before, 0x%x after" % (
                    addr, os.WEXITSTATUS(status), before, after))
        finally:
            m.close()
finally:
    os.close(fd)

if failed:
    sys.exit(1)
