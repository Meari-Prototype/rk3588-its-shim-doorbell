/** @file
 *
 *  Copyright (c) 2020, Jeremy Linton
 *  Copyright (c) 2023-2025, Mario Bălănică <mariobalanica02@gmail.com>
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#include <Guid/EventGroup.h>
#include <Library/ArmSmcLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/ItsShimLib.h>
#include <Library/RockchipPlatformLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <MsiDoorbell.h>
#include <VarStoreData.h>

#include "RK3588DxeFormSetGuid.h"
#include "ConfigTable.h"

typedef struct {
  UINT32    Id;
  CHAR16    *SupportedVarString;
} FDT_COMPAT_MODE_VAR;

STATIC FDT_COMPAT_MODE_VAR  mFdtCompatModeVarTable[] = {
  { FDT_COMPAT_MODE_VENDOR,   L"FdtCompatModeVendorSupported"   },
  { FDT_COMPAT_MODE_MAINLINE, L"FdtCompatModeMainlineSupported" },
};

STATIC
BOOLEAN
IsFdtCompatModeSupported (
  IN UINT32  CompatMode
  )
{
  return PlatformGetDtbFileGuid (CompatMode) != NULL;
}

/**
  报告使上一次启动结束的垫片 panic：SEC 本次启动跳过了垫片，
  并经 HOB 传递了 panic 记录（ItsShimPublishHob()）。
  记录写入调试日志与易失变量 ItsShimLastPanic（五个 UINT64：
  原因、ESR_EL2、ELR_EL2、FAR_EL2、MPIDR_EL1），
  OS 在下一次复位之前均可读取。
**/
STATIC
VOID
ReportItsShimPanic (
  VOID
  )
{
  VOID                     *Hob;
  CONST ITS_SHIM_HOB_DATA  *Data;
  EFI_STATUS               Status;

  Hob = GetFirstGuidHob (&gRK3588ItsShimHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (ITS_SHIM_HOB_DATA))) {
    return;
  }

  Data = GET_GUID_HOB_DATA (Hob);
  if ((Data->Flags & ITS_SHIM_HOB_SKIPPED) == 0) {
    return;
  }

  DEBUG ((
    DEBUG_ERROR,
    "ItsShim: the previous boot ended in a shim panic (reason %lu, ESR 0x%lx, ELR 0x%lx, FAR 0x%lx, MPIDR 0x%lx); "
    "the shim is off for this boot\n",
    Data->Panic,
    Data->PanicEsr,
    Data->PanicElr,
    Data->PanicFar,
    Data->PanicCpu
    ));

  Status = gRT->SetVariable (
                  L"ItsShimLastPanic",
                  &gRK3588DxeFormSetGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  5 * sizeof (UINT64),
                  (VOID *)&Data->Panic
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "ItsShim: Couldn't set ItsShimLastPanic. Status=%r\n", Status));
  }
}

/**
  把 SEC 确定的垫片本次启动运行或不运行的原因（ItsShimPublishHob()）
  发布为易失变量 ItsShimStatus（ITS_SHIM_STATUS_DATA），
  OS 在下一次复位之前均可读取。
**/
STATIC
VOID
PublishItsShimStatus (
  VOID
  )
{
  VOID                     *Hob;
  CONST ITS_SHIM_HOB_DATA  *Data;
  EFI_STATUS               Status;

  Hob = GetFirstGuidHob (&gRK3588ItsShimHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (ITS_SHIM_HOB_DATA))) {
    return;
  }

  Data = GET_GUID_HOB_DATA (Hob);
  DEBUG ((
    DEBUG_INFO,
    "ItsShim: status %u (ItsShimMode 0x%x, detail 0x%lx)\n",
    Data->Status.Status,
    Data->Status.Mode,
    Data->Status.Detail
    ));

  Status = gRT->SetVariable (
                  L"ItsShimStatus",
                  &gRK3588DxeFormSetGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  sizeof (Data->Status),
                  (VOID *)&Data->Status
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "ItsShim: Couldn't set ItsShimStatus. Status=%r\n", Status));
  }
}

/**
  ExitBootServices：此后不再有固件代码在 EL1 从固件卷运行。
  因此，请求垫片把固件卷设为对 EL1 与 EL0 只读、不可执行
  （ITS_SHIM_HVC_PROTECT_FIRMWARE）。
  设为只读后，在固件卷中运行的垫片 EL2 代码不受 OS 修改。
  该调用经 SMC 发出，由垫片截获处理
  （没有垫片时，TF-A 返回 NOT_SUPPORTED）。
**/
STATIC
VOID
EFIAPI
ItsShimExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  ARM_SMC_ARGS  Args;

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = ITS_SHIM_HVC_PROTECT_FIRMWARE;
  ArmCallSmc (&Args);
}

/**
  当垫片运行时，注册 ItsShimExitBootServices() 的事件。
**/
STATIC
VOID
SetupItsShimProtection (
  VOID
  )
{
  EFI_HOB_GUID_TYPE        *Hob;
  CONST ITS_SHIM_HOB_DATA  *Data;
  EFI_EVENT                Event;
  EFI_STATUS               Status;

  Hob = GetFirstGuidHob (&gRK3588ItsShimHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (ITS_SHIM_HOB_DATA))) {
    return;
  }

  Data = GET_GUID_HOB_DATA (Hob);
  if ((Data->Flags & ITS_SHIM_HOB_ACTIVE) == 0) {
    return;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  ItsShimExitBootServices,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &Event
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "ItsShim: Couldn't create the ExitBootServices event. Status=%r\n", Status));
  }
}

STATIC
BOOLEAN
IsAcpiPcieEcamCompatModeSupported (
  IN UINT32  CompatMode
  )
{
  switch (CompatMode) {
    case ACPI_PCIE_ECAM_COMPAT_MODE_AUTO:
    case ACPI_PCIE_ECAM_COMPAT_MODE_SINGLE_DEV:
    case ACPI_PCIE_ECAM_COMPAT_MODE_NXPMX6:
    case ACPI_PCIE_ECAM_COMPAT_MODE_GRAVITON:
      return TRUE;
  }

  return FALSE;
}

VOID
EFIAPI
ApplyConfigTableVariables (
  VOID
  )
{
  /* nothing to do here, the PCDs are read by AcpiPlatformDxe and FdtPlatformDxe */
}

/**
  在 EndOfDxe 封闭 TF-A 的 MSI 门铃服务：此后无论谁请求，TF-A 都拒绝启动
  PMU Cortex-M0。

  EndOfDxe 早于任何第三方代码（option ROM、驱动、OS 加载器）运行。
  AcpiPlatformDxe 在作出门铃决定之后立即封闭服务；本处理函数覆盖它没有作出
  决定的启动（设置中关闭了 ACPI，或它在更早的步骤失败）。DXE 内核按创建顺序
  的逆序通知同一 TPL 的事件组成员。AcpiPlatformDxe 依赖 RK3588Dxe 在创建本事
  件之后才安装的协议，因此它的处理函数先运行。若顺序相反，TF-A 会拒绝 START，
  该次启动不开启门铃。
**/
STATIC
VOID
EFIAPI
MsiDoorbellSealAtEndOfDxe (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  ARM_SMC_ARGS  Args;

  gBS->CloseEvent (Event);

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = MSI_DOORBELL_SIP_SEAL;
  ArmCallSmc (&Args);
  if ((UINT32)Args.Arg0 != 0) {
    DEBUG ((DEBUG_ERROR, "RK3588Dxe: MSI doorbell SEAL returned %d\n", (INT32)(UINT32)Args.Arg0));
  }
}

VOID
EFIAPI
SetupConfigTableVariables (
  VOID
  )
{
  UINTN                            Size;
  UINT32                           Var32;
  UINT8                            Var8;
  EFI_STATUS                       Status;
  UINTN                            Index;
  UINT32                           FirstFdtCompatModeSupported;
  FDT_OVERRIDE_PATH_VARSTORE_DATA  FdtOverridePath;
  EFI_EVENT                        Event;

  Size   = sizeof (UINT32);
  Status = gRT->GetVariable (
                  L"ConfigTableMode",
                  &gRK3588DxeFormSetGuid,
                  NULL,
                  &Size,
                  &Var32
                  );
  if (EFI_ERROR (Status)) {
    Status = PcdSet32S (PcdConfigTableMode, FixedPcdGet32 (PcdConfigTableModeDefault));
    ASSERT_EFI_ERROR (Status);
  }

  Size   = sizeof (UINT32);
  Status = gRT->GetVariable (
                  L"AcpiPcieEcamCompatMode",
                  &gRK3588DxeFormSetGuid,
                  NULL,
                  &Size,
                  &Var32
                  );
  if (EFI_ERROR (Status) || !IsAcpiPcieEcamCompatModeSupported (Var32)) {
    Status = PcdSet32S (PcdAcpiPcieEcamCompatMode, FixedPcdGet32 (PcdAcpiPcieEcamCompatModeDefault));
    ASSERT_EFI_ERROR (Status);
  }

  Size   = sizeof (UINT8);
  Status = gRT->GetVariable (
                  L"ItsShimMode",
                  &gRK3588DxeFormSetGuid,
                  NULL,
                  &Size,
                  &Var8
                  );
  if (EFI_ERROR (Status) || ((Var8 != ITS_SHIM_MODE_DISABLED) && !ITS_SHIM_MODE_ENABLES (Var8))) {
    //
    // 变量不存在，或其值 SEC 不接受（SEC 未开启垫片）。
    //
    Status = PcdSet8S (PcdItsShimMode, FixedPcdGet8 (PcdItsShimModeDefault));
    ASSERT_EFI_ERROR (Status);
  } else if ((Var8 & ITS_SHIM_MODE_MASK) == ITS_SHIM_MODE_NEXT_BOOT) {
    //
    // 仅本次启动开启（SEC 已读取该值）：
    // 当本次启动失败时，下一次启动不运行垫片。
    //
    Status = PcdSet8S (PcdItsShimMode, ITS_SHIM_MODE_DISABLED);
    ASSERT_EFI_ERROR (Status);
  }

  PublishItsShimStatus ();
  ReportItsShimPanic ();
  SetupItsShimProtection ();

  if (FixedPcdGetBool (PcdAcpiMsiDoorbellSupported)) {
    Size   = sizeof (UINT8);
    Status = gRT->GetVariable (
                    L"AcpiMsiDoorbell",
                    &gRK3588DxeFormSetGuid,
                    NULL,
                    &Size,
                    &Var8
                    );
    if (EFI_ERROR (Status) || (Var8 > ACPI_MSI_DOORBELL_NEXT_BOOT)) {
      Var8   = FixedPcdGet8 (PcdAcpiMsiDoorbellDefault);
      Status = PcdSet8S (PcdAcpiMsiDoorbell, Var8);
      ASSERT_EFI_ERROR (Status);
    } else if (Var8 == ACPI_MSI_DOORBELL_NEXT_BOOT) {
      //
      // 仅本次启动开启：现在就改回关闭，MCU 或 OS 停止响应时，下一次启动不
      // 再开启门铃。变量存储在 SD 卡或 eMMC 上时，改动稍后才写入介质；
      // AcpiPlatformDxe 在启动 MCU 之前请 RkFvbDxe 写盘，写盘失败时不启动
      // MCU。设置变量失败时，本次启动不使用门铃。
      //
      Status = PcdSet8S (PcdAcpiMsiDoorbell, ACPI_MSI_DOORBELL_DISABLED);
      ASSERT_EFI_ERROR (Status);
      if (EFI_ERROR (Status)) {
        Var8 = ACPI_MSI_DOORBELL_DISABLED;
      }
    }

    //
    // 本次启动生效的取值，供 AcpiPlatformDxe 使用。
    //
    Status = PcdSet8S (PcdAcpiMsiDoorbellThisBoot, Var8);
    ASSERT_EFI_ERROR (Status);

    Status = gBS->CreateEventEx (
                    EVT_NOTIFY_SIGNAL,
                    TPL_CALLBACK,
                    MsiDoorbellSealAtEndOfDxe,
                    NULL,
                    &gEfiEndOfDxeEventGroupGuid,
                    &Event
                    );
    ASSERT_EFI_ERROR (Status);
  }

  FirstFdtCompatModeSupported = FDT_COMPAT_MODE_UNSUPPORTED;

  for (Index = 0; Index < ARRAY_SIZE (mFdtCompatModeVarTable); Index++) {
    FDT_COMPAT_MODE_VAR  CompatModeVar       = mFdtCompatModeVarTable[Index];
    UINT8                CompatModeSupported = IsFdtCompatModeSupported (CompatModeVar.Id);

    Status = gRT->SetVariable (
                    CompatModeVar.SupportedVarString,
                    &gRK3588DxeFormSetGuid,
                    EFI_VARIABLE_BOOTSERVICE_ACCESS,
                    sizeof (CompatModeSupported),
                    &CompatModeSupported
                    );
    ASSERT_EFI_ERROR (Status);

    if (CompatModeSupported &&
        (FirstFdtCompatModeSupported == FDT_COMPAT_MODE_UNSUPPORTED))
    {
      FirstFdtCompatModeSupported = CompatModeVar.Id;
    }
  }

  Size   = sizeof (UINT32);
  Status = gRT->GetVariable (
                  L"FdtCompatMode",
                  &gRK3588DxeFormSetGuid,
                  NULL,
                  &Size,
                  &Var32
                  );
  if (EFI_ERROR (Status) || !IsFdtCompatModeSupported (Var32)) {
    UINT32  FdtCompatModeDefault = FixedPcdGet32 (PcdFdtCompatModeDefault);
    if (!IsFdtCompatModeSupported (FdtCompatModeDefault)) {
      FdtCompatModeDefault = FirstFdtCompatModeSupported;
    }

    Status = PcdSet32S (PcdFdtCompatMode, FdtCompatModeDefault);
    ASSERT_EFI_ERROR (Status);
  }

  Size   = sizeof (UINT8);
  Status = gRT->GetVariable (
                  L"FdtForceGop",
                  &gRK3588DxeFormSetGuid,
                  NULL,
                  &Size,
                  &Var8
                  );
  if (EFI_ERROR (Status)) {
    Status = PcdSet8S (PcdFdtForceGop, FixedPcdGet8 (PcdFdtForceGopDefault));
    ASSERT_EFI_ERROR (Status);
  }

  Size   = sizeof (UINT8);
  Status = gRT->GetVariable (
                  L"FdtSupportOverrides",
                  &gRK3588DxeFormSetGuid,
                  NULL,
                  &Size,
                  &Var8
                  );
  if (EFI_ERROR (Status)) {
    Status = PcdSet8S (PcdFdtSupportOverrides, FixedPcdGet8 (PcdFdtSupportOverridesDefault));
    ASSERT_EFI_ERROR (Status);
  }

  Size   = sizeof (UINT8);
  Status = gRT->GetVariable (
                  L"FdtOverrideFixup",
                  &gRK3588DxeFormSetGuid,
                  NULL,
                  &Size,
                  &Var8
                  );
  if (EFI_ERROR (Status)) {
    Status = PcdSet8S (PcdFdtOverrideFixup, FixedPcdGet8 (PcdFdtOverrideFixupDefault));
    ASSERT_EFI_ERROR (Status);
  }

  Size   = sizeof (FDT_OVERRIDE_PATH_VARSTORE_DATA);
  Status = gRT->GetVariable (
                  L"FdtOverrideBasePath",
                  &gRK3588DxeFormSetGuid,
                  NULL,
                  &Size,
                  &FdtOverridePath
                  );
  if (EFI_ERROR (Status) || (FdtOverridePath.Path[0] == L' ')) {
    if (FixedPcdGetSize (PcdFdtOverrideBasePathDefault) <= Size) {
      Status = PcdSetPtrS (PcdFdtOverrideBasePath, &Size, FixedPcdGetPtr (PcdFdtOverrideBasePathDefault));
    } else {
      ASSERT (FALSE);
      ZeroMem (&FdtOverridePath, Size);
      Status = PcdSetPtrS (PcdFdtOverrideBasePath, &Size, &FdtOverridePath);
    }

    ASSERT_EFI_ERROR (Status);
  }

  Size   = sizeof (FDT_OVERRIDE_PATH_VARSTORE_DATA);
  Status = gRT->GetVariable (
                  L"FdtOverrideOverlayPath",
                  &gRK3588DxeFormSetGuid,
                  NULL,
                  &Size,
                  &FdtOverridePath
                  );
  if (EFI_ERROR (Status) || (FdtOverridePath.Path[0] == L' ')) {
    if (FixedPcdGetSize (PcdFdtOverrideOverlayPathDefault) <= Size) {
      Status = PcdSetPtrS (PcdFdtOverrideOverlayPath, &Size, FixedPcdGetPtr (PcdFdtOverrideOverlayPathDefault));
    } else {
      ASSERT (FALSE);
      ZeroMem (&FdtOverridePath, Size);
      Status = PcdSetPtrS (PcdFdtOverrideOverlayPath, &Size, &FdtOverridePath);
    }

    ASSERT_EFI_ERROR (Status);
  }
}
