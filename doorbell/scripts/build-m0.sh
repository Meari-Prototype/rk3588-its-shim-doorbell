#!/bin/sh
# build-m0.sh：单独编译 PMU Cortex-M0 门铃固件，打印大小与 SHA-256，并生成反汇编清单。
# 源码：doorbell/src/arm-trusted-firmware/plat/rockchip/rk3588/drivers/msi_doorbell/m0（随 TF-A 补丁 0010 进入固件树，
# 编译 TF-A 时由 platform.mk 调用同一个 Makefile，二进制经 .incbin 嵌入 BL31）。
# 输出：仓库根目录下的 out/doorbell-m0（未纳入版本控制）。
# 支持原生 Linux/WSL 直接运行，也支持在 Windows Git Bash 中自动转发至 WSL 运行（均需 arm-none-eabi-gcc）。
set -e
DB=$(cd "$(dirname "$0")/.." && pwd)                    # doorbell 目录

run_build() {
  make -s -C "$1" BUILD="$2"
  arm-none-eabi-size "$2/rk3588m0_doorbell.elf"
  sha256sum "$2/rk3588m0_doorbell.bin"
  arm-none-eabi-objdump -d "$2/rk3588m0_doorbell.elf" > "$2/rk3588m0_doorbell.lst"
  echo "disassembly: $2/rk3588m0_doorbell.lst"
}

case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*)
    export MSYS_NO_PATHCONV=1                          # 禁止 Git Bash 改写 WSL 路径参数
    M0=$(wsl -e wslpath -u "$(cygpath -m "$DB")")/src/arm-trusted-firmware/plat/rockchip/rk3588/drivers/msi_doorbell/m0
    OUT=$(wsl -e wslpath -u "$(cygpath -m "$DB/..")")/out/doorbell-m0
    wsl -e bash -c 'set -e
      make -s -C "$1" BUILD="$2"
      arm-none-eabi-size "$2/rk3588m0_doorbell.elf"
      sha256sum "$2/rk3588m0_doorbell.bin"
      arm-none-eabi-objdump -d "$2/rk3588m0_doorbell.elf" > "$2/rk3588m0_doorbell.lst"
      echo "disassembly: $2/rk3588m0_doorbell.lst"' build-m0 "$M0" "$OUT"
    ;;
  *)
    M0="$DB/src/arm-trusted-firmware/plat/rockchip/rk3588/drivers/msi_doorbell/m0"
    OUT="$(cd "$DB/.." && pwd)/out/doorbell-m0"
    run_build "$M0" "$OUT"
    ;;
esac
