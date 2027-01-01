/* decode-test 测试驱动：rk3588-its-shim-doorbell。在宿主机上用 edk2 Base.h 的最小替身编译固件树里的 ItsShimDecode.c，
   从 stdin 读指令字（十六进制，每行一个），打印译码器对每个字的结果：被拒绝时为 "<hex> 0"，否则为
   "<hex> 1 pair load size ext rt rt2 rn addr regoff rm option shift imm"。 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include "Base.h"
#include "ItsShimDecode.h"

int main (void)
{
  char line[64];
  while (fgets (line, sizeof line, stdin)) {
    UINT32 insn = (UINT32)strtoul (line, NULL, 16);
    ITS_SHIM_ACCESS a;
    if (!ItsShimDecode (insn, &a)) {
      printf ("%08x 0\n", insn);
      continue;
    }
    printf ("%08x 1 %u %u %u %u %u %u %u %u %u %u %u %u %lld\n", insn, a.Pair, a.Load, a.Size, a.Extend, a.Rt, a.Rt2,
            a.Rn, a.Addressing, a.RegOffset, a.Rm, a.Option, a.Shift, (long long)a.Imm);
  }
  return 0;
}
