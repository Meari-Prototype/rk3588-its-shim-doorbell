/** @file
 *
 *  按请求把 UEFI 变量存储写入其持久介质。
 *
 *  RkFvbDxe 在内存中保存变量存储。在 SPI NOR 上时，每次改动立即写入闪存。在
 *  SD 卡或 eMMC 上时，RkFvbDxe 在 EndOfDxe、ReadyToBoot、此后每次加载映像之
 *  前以及 ResetSystem 时把整个变量存储写入启动盘；两次写盘之间的改动，在开发
 *  板停止响应或断电时丢失。必须等到变量改动落盘才能继续的驱动调用 Sync ()。
 *
 *  Copyright (c) 2026, Meari
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#ifndef __ROCKCHIP_NV_STORAGE_SYNC_H__
#define __ROCKCHIP_NV_STORAGE_SYNC_H__

#define ROCKCHIP_NV_STORAGE_SYNC_PROTOCOL_GUID \
  { 0x3d031d24, 0x7d36, 0x45c9, { 0xad, 0x09, 0x32, 0xce, 0xe4, 0x0d, 0x0f, 0x6f } }

typedef struct _ROCKCHIP_NV_STORAGE_SYNC_PROTOCOL ROCKCHIP_NV_STORAGE_SYNC_PROTOCOL;

/**
  变量存储自上次写入持久介质后有改动时，把它写入持久介质。

  在 TPL_CALLBACK 或更低的 TPL 调用。启动盘在 EndOfDxe 之后才查找，那时其
  块设备已连接；更早的调用返回 EFI_NOT_READY，不影响之后的写盘。

  @param[in]  This  协议实例。

  @retval EFI_SUCCESS    持久介质上的变量存储与内存中的相同。
  @retval EFI_NOT_READY  EndOfDxe 尚未发出，变量存储在启动盘上。
  @retval EFI_NOT_FOUND  没有持久介质：变量改动在复位后丢失。
  @retval Others         写入或刷新启动盘失败。
**/
typedef
EFI_STATUS
(EFIAPI *ROCKCHIP_NV_STORAGE_SYNC)(
  IN ROCKCHIP_NV_STORAGE_SYNC_PROTOCOL  *This
  );

struct _ROCKCHIP_NV_STORAGE_SYNC_PROTOCOL {
  ROCKCHIP_NV_STORAGE_SYNC    Sync;
};

extern EFI_GUID  gRockchipNvStorageSyncProtocolGuid;

#endif // __ROCKCHIP_NV_STORAGE_SYNC_H__
