/** @file
 *
 *  ACPI platform driver
 *
 *  Copyright (c) 2020, Jeremy Linton
 *  Copyright (c) 2024, Mario Bălănică <mariobalanica02@gmail.com>
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#include <IndustryStandard/AcpiAml.h>
#include <IndustryStandard/IoRemappingTable.h>
#include <Protocol/AcpiTable.h>
#include <Protocol/ExitBootServicesOsNotify.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/NonDiscoverableDevice.h>
#include <Protocol/PciRootBridgeIo.h>
#include <Library/AcpiLib.h>
#include <Library/ArmLib.h>
#include <Library/ArmSmcLib.h>
#include <AcpiHelperMacros.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/ItsShimLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/NvStorageSync.h>
#include <AcpiTables.h>
#include <MsiDoorbell.h>
#include <VarStoreData.h>

STATIC CONST EFI_GUID  mAcpiTableFile = {
  0x7E374E25, 0x8E01, 0x4FEE, { 0x87, 0xf2, 0x39, 0x0C, 0x23, 0xC6, 0x06, 0xCD }
};

STATIC EFI_ACPI_SDT_PROTOCOL        *mAcpiSdtProtocol;
STATIC EFI_ACPI_DESCRIPTION_HEADER  *mDsdtTable;

STATIC BOOLEAN  mIsSdmmcBoot = FALSE;
STATIC BOOLEAN  mItsShimActive = FALSE;

//
// 主桥库已初始化其控制器（并为每个控制器建立根桥）的 PCIe 段，
// 在 EndOfDxe 时查得。
//
STATIC UINT32  mPcieInitializedSegments = 0;

#define SDT_PATTERN_LEN  (AML_NAME_SEG_SIZE + 1)

//
// Simple NameOp integer patcher.
// Does not allocate memory and can be safely used at ExitBootServices.
//
STATIC
EFI_STATUS
AcpiUpdateSdtNameInteger (
  IN  EFI_ACPI_DESCRIPTION_HEADER  *AcpiTable,
  IN  CHAR8                        Name[AML_NAME_SEG_SIZE],
  IN  UINTN                        Value
  )
{
  UINTN   Index;
  CHAR8   Pattern[SDT_PATTERN_LEN];
  UINT8   *SdtPtr;
  UINT32  DataSize;
  UINT32  ValueOffset;

  if (AcpiTable->Length <= SDT_PATTERN_LEN) {
    return EFI_INVALID_PARAMETER;
  }

  SdtPtr = (UINT8 *)AcpiTable;
  //
  // Do a single NameOp variable replacement. These are of the
  // form "08 XXXX SIZE VAL", where SIZE is: 0A=byte, 0B=word, 0C=dword,
  // XXXX is the name and VAL is the value.
  //
  Pattern[0] = AML_NAME_OP;
  CopyMem (Pattern + 1, Name, AML_NAME_SEG_SIZE);

  ValueOffset = SDT_PATTERN_LEN + 1;

  for (Index = 0; Index < (AcpiTable->Length - SDT_PATTERN_LEN); Index++) {
    if (CompareMem (SdtPtr + Index, Pattern, SDT_PATTERN_LEN) == 0) {
      switch (SdtPtr[Index + SDT_PATTERN_LEN]) {
        case AML_QWORD_PREFIX:
          DataSize = sizeof (UINT64);
          break;
        case AML_DWORD_PREFIX:
          DataSize = sizeof (UINT32);
          break;
        case AML_WORD_PREFIX:
          DataSize = sizeof (UINT16);
          break;
        case AML_ONE_OP:
        case AML_ZERO_OP:
          ValueOffset--;
        // Fallthrough
        case AML_BYTE_PREFIX:
          DataSize = sizeof (UINT8);
          break;
        default:
          return EFI_UNSUPPORTED;
      }

      CopyMem (SdtPtr + Index + ValueOffset, &Value, DataSize);
      return EFI_SUCCESS;
    }
  }

  return EFI_NOT_FOUND;
}

STATIC
VOID
EFIAPI
AcpiDsdtFixupStatus (
  IN EFI_ACPI_SDT_PROTOCOL  *AcpiSdtProtocol,
  IN EFI_ACPI_HANDLE        TableHandle
  )
{
  EFI_STATUS  Status;
  UINTN       Index;

  struct {
    CHAR8      *ObjectPath;
    BOOLEAN    Enabled;
  } DevStatus[] = {
    { "\\_SB.PCI0._STA", PcdGet32 (PcdPcie30State) == PCIE30_STATE_ENABLED  },
    { "\\_SB.PCI1._STA", PcdGet32 (PcdPcie30State) == PCIE30_STATE_ENABLED &&
      FixedPcdGetBool (PcdPcie30x2Supported) &&
      PcdGet8 (PcdPcie30PhyMode) != PCIE30_PHY_MODE_AGGREGATION },
    { "\\_SB.PCI2._STA", PcdGet32 (PcdComboPhy1Mode) == COMBO_PHY_MODE_PCIE },
    { "\\_SB.PCI3._STA", PcdGet32 (PcdComboPhy2Mode) == COMBO_PHY_MODE_PCIE },
    { "\\_SB.PCI4._STA", PcdGet32 (PcdComboPhy0Mode) == COMBO_PHY_MODE_PCIE },
    { "\\_SB.ATA0._STA", PcdGet32 (PcdComboPhy0Mode) == COMBO_PHY_MODE_SATA },
    { "\\_SB.ATA1._STA", PcdGet32 (PcdComboPhy1Mode) == COMBO_PHY_MODE_SATA },
    { "\\_SB.ATA2._STA", PcdGet32 (PcdComboPhy2Mode) == COMBO_PHY_MODE_SATA },
  };

  for (Index = 0; Index < ARRAY_SIZE (DevStatus); Index++) {
    if (DevStatus[Index].Enabled == FALSE) {
      Status = AcpiAmlObjectUpdateInteger (
                 AcpiSdtProtocol,
                 TableHandle,
                 DevStatus[Index].ObjectPath,
                 0x0
                 );
      if (EFI_ERROR (Status)) {
        DEBUG ((
          DEBUG_ERROR,
          "AcpiPlatform: Failed to patch %a. Status=%r\n",
          DevStatus[Index].ObjectPath,
          Status
          ));
      }
    }
  }
}

//
// EL2 垫片之下的 GIC ITS（见 ItsShimLib.h）。
//
#pragma pack(1)

typedef struct {
  EFI_ACPI_6_0_IO_REMAPPING_ITS_NODE    Node;
  UINT32                                Identifier;
} RK3588_IORT_ITS_NODE;

//
// IORT 修订号 0 所定义的 Root Complex 节点（ID 映射之前为 32 字节）。
// EFI_ACPI_6_0_IO_REMAPPING_RC_NODE 是之后修订的布局。
//
typedef struct {
  EFI_ACPI_6_0_IO_REMAPPING_NODE        Node;
  UINT32                                CacheCoherent;
  UINT8                                 AllocationHints;
  UINT16                                Reserved;
  UINT8                                 MemoryAccessFlags;
  UINT32                                AtsAttribute;
  UINT32                                PciSegmentNumber;
  EFI_ACPI_6_0_IO_REMAPPING_ID_TABLE    IdMap;
} RK3588_IORT_RC_NODE;

typedef struct {
  EFI_ACPI_6_0_IO_REMAPPING_TABLE    Header;
  RK3588_IORT_ITS_NODE               Its[2];
  RK3588_IORT_RC_NODE                Rc[NUM_PCIE_CONTROLLER];
} RK3588_IORT;

STATIC_ASSERT (OFFSET_OF (RK3588_IORT_RC_NODE, IdMap) == 32, "IORT rev 0 root complex node");

#pragma pack()

STATIC CONST UINT64  mGicItsBase[] = {
  RK3588_GIC_ITS0_BASE,
  RK3588_GIC_ITS1_BASE
};

/**
  判断 GIC ITS 垫片是否在 EL2 运行。以下三个条件同时成立时为是：
  - SEC 在其 HOB 中报告垫片在运行（SEC 安装了垫片并预留了其内存）；
  - 固件运行在 EL1；
  - 垫片内存中有垫片安装时写入的签名。

  @retval TRUE   垫片正在运行。
  @retval FALSE  垫片未运行。
**/
STATIC
BOOLEAN
IsItsShimActive (
  VOID
  )
{
  VOID                     *Hob;
  CONST ITS_SHIM_HOB_DATA  *Data;

  Hob = GetFirstGuidHob (&gRK3588ItsShimHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (ITS_SHIM_HOB_DATA))) {
    return FALSE;
  }

  Data = GET_GUID_HOB_DATA (Hob);
  if (((Data->Flags & ITS_SHIM_HOB_ACTIVE) == 0) || (ArmReadCurrentEL () != AARCH64_EL1)) {
    return FALSE;
  }

  return *(volatile UINT64 *)(UINTN)ITS_SHIM_BASE == ITS_SHIM_SIGNATURE;
}

/**
  判断 IORT 可能产生的每个 DeviceID 是否都在目标 ITS 的 DeviceID 位宽之内。
  DeviceID 位宽取自 GITS_TYPER.Devbits [17:13]，
  该字段的值为位数减一。
**/
STATIC
BOOLEAN
AcpiItsDeviceIdsFit (
  VOID
  )
{
  UINT64  Typer;
  UINT32  Devbits;
  UINT32  MaxId;
  UINTN   Index;

  for (Index = 0; Index < ARRAY_SIZE (mGicItsBase); Index++) {
    Typer   = MmioRead64 (mGicItsBase[Index] + 0x0008);
    Devbits = (UINT32)((Typer >> 13) & 0x1F) + 1;
    //
    // ITS1 服务段 0-1，ITS0 服务段 2-4（AcpiInstallIort()）。
    //
    MaxId = (UINT32)((PCIE_BUS_LIMIT ((Index == 1) ? 1 : NUM_PCIE_CONTROLLER - 1) << 8) | 0xFF);
    if ((Devbits < 32) && ((MaxId >> Devbits) != 0)) {
      DEBUG ((
        DEBUG_ERROR,
        "AcpiPlatform: ITS%u has %u DeviceID bits, DeviceID 0x%x needs more; ITS not described\n",
        Index,
        Devbits,
        MaxId
        ));
      return FALSE;
    }
  }

  return TRUE;
}

/**
  安装 IORT。
  IORT 把每个 PCIe 段的 requester ID 路由到对应的 ITS。

  @param[in]  AcpiTableProtocol  ACPI 表协议。
  @param[out] TableKey           所安装表的键值。

  @retval EFI_SUCCESS          已安装 IORT。
  @retval EFI_ALREADY_STARTED  已存在 IORT。
  @retval Others               未安装 IORT。
**/
STATIC
EFI_STATUS
AcpiInstallIort (
  IN  EFI_ACPI_TABLE_PROTOCOL  *AcpiTableProtocol,
  OUT UINTN                    *TableKey
  )
{
  EFI_STATUS                   Status;
  EFI_ACPI_DESCRIPTION_HEADER  *Table;
  RK3588_IORT                  *Iort;
  UINTN                        Index;
  UINTN                        Key;

  Index  = 0;
  Status = AcpiLocateTableBySignature (
             mAcpiSdtProtocol,
             EFI_ACPI_6_2_IO_REMAPPING_TABLE_SIGNATURE,
             &Index,
             &Table,
             &Key
             );
  if (!EFI_ERROR (Status)) {
    return EFI_ALREADY_STARTED;
  }

  //
  // OEM 各字段取自 MADT。
  //
  Index  = 0;
  Status = AcpiLocateTableBySignature (
             mAcpiSdtProtocol,
             EFI_ACPI_6_0_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE,
             &Index,
             &Table,
             &Key
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Iort = AllocateZeroPool (sizeof (RK3588_IORT));
  if (Iort == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Iort->Header.Header.Signature       = EFI_ACPI_6_2_IO_REMAPPING_TABLE_SIGNATURE;
  Iort->Header.Header.Length          = sizeof (RK3588_IORT);
  Iort->Header.Header.Revision        = EFI_ACPI_IO_REMAPPING_TABLE_REVISION_00;
  CopyMem (Iort->Header.Header.OemId, Table->OemId, sizeof (Iort->Header.Header.OemId));
  Iort->Header.Header.OemTableId      = Table->OemTableId;
  Iort->Header.Header.OemRevision     = Table->OemRevision;
  Iort->Header.Header.CreatorId       = Table->CreatorId;
  Iort->Header.Header.CreatorRevision = Table->CreatorRevision;
  Iort->Header.NumNodes               = ARRAY_SIZE (Iort->Its) + ARRAY_SIZE (Iort->Rc);
  Iort->Header.NodeOffset             = OFFSET_OF (RK3588_IORT, Its);

  for (Index = 0; Index < ARRAY_SIZE (Iort->Its); Index++) {
    Iort->Its[Index].Node.Node.Type         = EFI_ACPI_IORT_TYPE_ITS_GROUP;
    Iort->Its[Index].Node.Node.Length       = sizeof (RK3588_IORT_ITS_NODE);
    Iort->Its[Index].Node.NumItsIdentifiers = 1;
    Iort->Its[Index].Identifier             = (UINT32)Index;    // MADT 中的 GicItsId
  }

  //
  // requester ID 原样作为 DeviceID 到达 ITS。
  // 与 RK3588 设备树相同，段 0-1（PCIe 3.0）使用 ITS1，段 2-4（PCIe 2.0）使用 ITS0。
  // 各段有各自的总线范围（Rk3588Pcie.h），因此同一个 ITS 上的 ID 不会重叠。
  // 当 MCFG 经设备 1 访问某段的端点时，
  // AcpiFixupPcieEcam() 缩小该段的映射。
  //
  for (Index = 0; Index < ARRAY_SIZE (Iort->Rc); Index++) {
    Iort->Rc[Index].Node.Type               = EFI_ACPI_IORT_TYPE_ROOT_COMPLEX;
    Iort->Rc[Index].Node.Length             = sizeof (RK3588_IORT_RC_NODE);
    Iort->Rc[Index].Node.NumIdMappings      = 1;
    Iort->Rc[Index].Node.IdReference        = OFFSET_OF (RK3588_IORT_RC_NODE, IdMap);
    Iort->Rc[Index].AtsAttribute            = EFI_ACPI_IORT_ROOT_COMPLEX_ATS_UNSUPPORTED;
    Iort->Rc[Index].PciSegmentNumber        = (UINT32)Index;
    Iort->Rc[Index].IdMap.InputBase         = (UINT32)(PCIE_BUS_BASE (Index) << 8);
    Iort->Rc[Index].IdMap.NumIds            = (PCIE_BUS_COUNT << 8) - 1;
    Iort->Rc[Index].IdMap.OutputBase        = (UINT32)(PCIE_BUS_BASE (Index) << 8);
    Iort->Rc[Index].IdMap.OutputReference   = (Index < 2) ? OFFSET_OF (RK3588_IORT, Its[1])
                                                          : OFFSET_OF (RK3588_IORT, Its[0]);
  }

  AcpiUpdateChecksum ((UINT8 *)Iort, Iort->Header.Header.Length);

  Status = AcpiTableProtocol->InstallAcpiTable (
                                AcpiTableProtocol,
                                Iort,
                                Iort->Header.Header.Length,
                                TableKey
                                );
  FreePool (Iort);
  return Status;
}

/**
  当 MCFG 使 OS 经设备 1 访问某段的端点时（单设备 ECAM 的规避：
  基址 + 0x8000，iATU 处于 CFG shift 模式），使 IORT 把 OS 在该段
  看到的 requester ID 映射为端点实际使用的 requester ID。
  端点记录其收到的配置写请求中的总线号与设备号。
  因此，其 MSI 携带的 requester ID 为 B:01.f，
  而 OS 枚举到的该设备为 B:00.f。

  该映射覆盖功能 0-7：这种模式下 OS 仅看到一条总线，
  不支持功能数超过 8 的 ARI 设备。

  @param[in]  Segment  PCIe 段。
  @param[in]  Bus      OS 看到该端点所在的总线。
**/
STATIC
VOID
AcpiIortMapToDevice1 (
  IN  UINTN   Segment,
  IN  UINT32  Bus
  )
{
  EFI_STATUS                   Status;
  EFI_ACPI_DESCRIPTION_HEADER  *Table;
  RK3588_IORT                  *Iort;
  UINTN                        Index;
  UINTN                        Key;

  Index  = 0;
  Status = AcpiLocateTableBySignature (
             mAcpiSdtProtocol,
             EFI_ACPI_6_2_IO_REMAPPING_TABLE_SIGNATURE,
             &Index,
             &Table,
             &Key
             );
  if (EFI_ERROR (Status) || (Table->Length != sizeof (RK3588_IORT)) ||
      (Segment >= NUM_PCIE_CONTROLLER) || (Bus > 0xFF))
  {
    DEBUG ((
      DEBUG_ERROR,
      "AcpiPlatform: Couldn't map segment %u to device 1 in the IORT (Status=%r); its MSIs won't work\n",
      Segment,
      Status
      ));
    return;
  }

  Iort                               = (RK3588_IORT *)Table;
  Iort->Rc[Segment].IdMap.InputBase  = Bus << 8;
  Iort->Rc[Segment].IdMap.NumIds     = 7;                   // 功能 0-7
  Iort->Rc[Segment].IdMap.OutputBase = (Bus << 8) | (1 << 3);
  AcpiUpdateChecksum ((UINT8 *)Iort, Iort->Header.Header.Length);
}

/**
  安装一份 MADT 副本代替原表。
  副本末尾为每个 ITS 追加一个 GIC ITS 结构。

  @retval EFI_SUCCESS          MADT 已描述各 ITS。
  @retval EFI_ALREADY_STARTED  MADT 中已有 GIC ITS 结构。
  @retval Others               MADT 未改变。
**/
STATIC
EFI_STATUS
AcpiMadtAddGicIts (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTableProtocol
  )
{
  EFI_STATUS                      Status;
  EFI_ACPI_DESCRIPTION_HEADER     *Madt;
  EFI_ACPI_DESCRIPTION_HEADER     *NewMadt;
  EFI_ACPI_6_0_GIC_ITS_STRUCTURE  *Its;
  CONST UINT8                     *Entry;
  CONST UINT8                     *End;
  UINTN                           Remaining;
  UINTN                           Index;
  UINTN                           TableKey;
  UINTN                           NewTableKey;

  Index  = 0;
  Status = AcpiLocateTableBySignature (
             mAcpiSdtProtocol,
             EFI_ACPI_6_0_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE,
             &Index,
             &Madt,
             &TableKey
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Madt->Length < sizeof (EFI_ACPI_6_0_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER)) {
    return EFI_VOLUME_CORRUPTED;
  }

  //
  // 每个中断控制器结构都以其 Type 与 Length 开头。
  //
  Entry = (CONST UINT8 *)Madt + sizeof (EFI_ACPI_6_0_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER);
  End   = (CONST UINT8 *)Madt + Madt->Length;
  while (Entry < End) {
    Remaining = (UINTN)(End - Entry);
    if ((Remaining < 2) || (Entry[1] < 2) || (Entry[1] > Remaining)) {
      return EFI_VOLUME_CORRUPTED;
    }

    if (Entry[0] == EFI_ACPI_6_0_GIC_ITS) {
      return EFI_ALREADY_STARTED;
    }

    Entry += Entry[1];
  }

  NewMadt = AllocateZeroPool (Madt->Length + sizeof (*Its) * ARRAY_SIZE (mGicItsBase));
  if (NewMadt == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  CopyMem (NewMadt, Madt, Madt->Length);
  Its = (EFI_ACPI_6_0_GIC_ITS_STRUCTURE *)((UINT8 *)NewMadt + Madt->Length);
  for (Index = 0; Index < ARRAY_SIZE (mGicItsBase); Index++) {
    Its[Index].Type                = EFI_ACPI_6_0_GIC_ITS;
    Its[Index].Length              = sizeof (EFI_ACPI_6_0_GIC_ITS_STRUCTURE);
    Its[Index].GicItsId            = (UINT32)Index;
    Its[Index].PhysicalBaseAddress = mGicItsBase[Index];
  }

  NewMadt->Length += sizeof (*Its) * ARRAY_SIZE (mGicItsBase);
  AcpiUpdateChecksum ((UINT8 *)NewMadt, NewMadt->Length);

  Status = AcpiTableProtocol->InstallAcpiTable (
                                AcpiTableProtocol,
                                NewMadt,
                                NewMadt->Length,
                                &NewTableKey
                                );
  FreePool (NewMadt);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = AcpiTableProtocol->UninstallAcpiTable (AcpiTableProtocol, TableKey);
  if (EFI_ERROR (Status)) {
    AcpiTableProtocol->UninstallAcpiTable (AcpiTableProtocol, NewTableKey);
    return Status;
  }

  return EFI_SUCCESS;
}

/**
  清除 FADT 启动架构标志中的 "MSI Not Supported"，
  因为 MADT 此时已描述 MSI 控制器。
**/
STATIC
VOID
AcpiFadtClearMsiNotSupported (
  VOID
  )
{
  EFI_STATUS                                 Status;
  EFI_ACPI_6_3_FIXED_ACPI_DESCRIPTION_TABLE  *Fadt;
  UINTN                                      Index;
  UINTN                                      TableKey;

  Index  = 0;
  Status = AcpiLocateTableBySignature (
             mAcpiSdtProtocol,
             EFI_ACPI_6_3_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE,
             &Index,
             (EFI_ACPI_DESCRIPTION_HEADER **)&Fadt,
             &TableKey
             );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't locate ACPI FADT table! Status=%r\n", Status));
    return;
  }

  Fadt->IaPcBootArch &= (UINT16)~EFI_ACPI_6_3_MSI_NOT_SUPPORTED;
  AcpiUpdateChecksum ((UINT8 *)Fadt, Fadt->Header.Length);
}

/**
  向 OS 描述各 GIC ITS：IORT、MADT 中的 GIC ITS 结构与 FADT 的 MSI 标志。
  仅当 EL2 垫片使 ITS 可用时执行。

  已存在的 IORT 或 MADT GIC ITS 结构来自其他来源，
  可能与垫片不符（设备 1 映射、ITS 标识符）。
  此时不描述 ITS。

  @retval TRUE   已描述 ITS。
  @retval FALSE  未描述 ITS，OS 将使用线中断（INTx）。
**/
STATIC
BOOLEAN
AcpiDescribeItsShim (
  VOID
  )
{
  EFI_STATUS               Status;
  EFI_ACPI_TABLE_PROTOCOL  *AcpiTableProtocol;
  UINTN                    IortKey;

  if (!AcpiItsDeviceIdsFit ()) {
    return FALSE;
  }

  Status = gBS->LocateProtocol (
                  &gEfiAcpiTableProtocolGuid,
                  NULL,
                  (VOID **)&AcpiTableProtocol
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't locate gEfiAcpiTableProtocolGuid! Status=%r\n", Status));
    return FALSE;
  }

  IortKey = 0;
  Status  = AcpiInstallIort (AcpiTableProtocol, &IortKey);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't install the IORT. Status=%r\n", Status));
    return FALSE;
  }

  Status = AcpiMadtAddGicIts (AcpiTableProtocol);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't add the GIC ITS to the MADT. Status=%r\n", Status));
    AcpiTableProtocol->UninstallAcpiTable (AcpiTableProtocol, IortKey);
    return FALSE;
  }

  AcpiFadtClearMsiNotSupported ();
  DEBUG ((DEBUG_INFO, "AcpiPlatform: GIC ITS described, EL2 shim active\n"));
  return TRUE;
}

//
// 门铃使用的 GIC Distributor 寄存器。
//
#define RK3588_GICD_TYPER                 0x0004
#define RK3588_GICD_TYPER_MBIS            BIT16
#define RK3588_GICD_TYPER_ITLINES(Typer)  ((Typer) & 0x1F)
#define RK3588_GICD_CLRSPI_NSR            0x0048
#define RK3588_GICD_ICENABLER             0x0180
#define RK3588_GICD_ISPENDR               0x0200
#define RK3588_GICD_ICPENDR               0x0280

#define MSI_DOORBELL_START_TIMEOUT_US  100000
#define MSI_DOORBELL_TEST_TIMEOUT_US   10000
#define MSI_DOORBELL_POLL_US           10

STATIC_ASSERT (MSI_DOORBELL_SLOT_COUNT <= MSI_DOORBELL_MAX_SLOTS, "too many doorbell slots");
STATIC_ASSERT (
  MSI_DOORBELL_SLOT_FRAME (MSI_DOORBELL_SLOT_COUNT) <= MSI_DOORBELL_BLOCK_SIZE,
  "doorbell slots outside the block"
  );
STATIC_ASSERT ((MSI_DOORBELL_BLOCK_BASE + MSI_DOORBELL_BLOCK_SIZE) <= ITS_SHIM_BASE, "doorbell block overlaps the ITS shim");
STATIC_ASSERT (OFFSET_OF (MSI_DOORBELL_STATUS_DATA, TfaResult) == MSI_DOORBELL_STATUS_SIZE_V1, "MsiDoorbellStatus fields moved");
STATIC_ASSERT (OFFSET_OF (MSI_DOORBELL_STATUS_DATA, Sram7PrevFirst) == 64, "MsiDoorbellStatus fields moved");
STATIC_ASSERT (OFFSET_OF (MSI_DOORBELL_STATUS_DATA, Sram7PrevTest) == 72, "MsiDoorbellStatus fields moved");
STATIC_ASSERT (sizeof (MSI_DOORBELL_STATUS_DATA) == 80, "MsiDoorbellStatus size");

//
// 本次启动 AcpiDescribeMsiDoorbells () 加入 MADT 的 GIC MSI Frame 数。
//
STATIC UINT32  mMsiDoorbellFrameCount;

//
// FACS Hardware Signature 覆盖的内容（AcpiInstallMsiDoorbellFacs）。
//
typedef struct {
  UINT32    MadtCrc;              // 发布的 MADT
  UINT32    IortCrc;              // 没有 IORT 时为 0
  UINT32    ItsShimDescribed;     // ACPI 表描述了 ITS 垫片
  UINT32    ItsShimResident;      // 垫片驻留在 EL2（无论是否描述）
  UINT32    EcamCompatMode;       // 设置项的取值（含 AUTO）
  UINT32    FrameCount;           // 门铃 Frame 数，没有时为 0
  UINT32    FirstIntid;
  UINT32    Reserved;
  UINT64    BlockBase;
  UINT64    SlotMask;
} MSI_DOORBELL_HW_SIGNATURE;

/**
  判断本次启动是否开启了 GIC ITS 垫片：SEC 读取 ItsShimMode 变量并在其 HOB
  中报告，无论垫片是否装成。
**/
STATIC
BOOLEAN
IsItsShimEnabledForThisBoot (
  VOID
  )
{
  VOID                     *Hob;
  CONST ITS_SHIM_HOB_DATA  *Data;

  Hob = GetFirstGuidHob (&gRK3588ItsShimHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (ITS_SHIM_HOB_DATA))) {
    return FALSE;
  }

  Data = GET_GUID_HOB_DATA (Hob);
  return ((Data->Flags & ITS_SHIM_HOB_ACTIVE) != 0) || ITS_SHIM_MODE_ENABLES (Data->Status.Mode);
}

/**
  按 MCU 看到的内容（DRAM 中）读门铃块的一个字。
**/
STATIC
UINT32
MsiDoorbellRead (
  IN UINTN  Offset
  )
{
  UINTN  Address;

  Address = MSI_DOORBELL_BLOCK_BASE + Offset;
  InvalidateDataCacheRange ((VOID *)Address, sizeof (UINT32));
  return MmioRead32 (Address);
}

/**
  写门铃块的一个字，并写回 DRAM，MCU 从 DRAM 读取。
**/
STATIC
VOID
MsiDoorbellWrite (
  IN UINTN   Offset,
  IN UINT32  Value
  )
{
  UINTN  Address;

  Address = MSI_DOORBELL_BLOCK_BASE + Offset;
  MmioWrite32 (Address, Value);
  WriteBackInvalidateDataCacheRange ((VOID *)Address, sizeof (UINT32));
}

/**
  使用的门铃槽：从 MSI_DOORBELL_FIRST_INTID 起每个 INTID 一个，
  MSI_DOORBELL_SKIP_INTID 除外。
**/
STATIC
UINT64
MsiDoorbellSlotMask (
  VOID
  )
{
  return (LShiftU64 (1, MSI_DOORBELL_SLOT_COUNT) - 1) &
         ~LShiftU64 (1, MSI_DOORBELL_SKIP_INTID - MSI_DOORBELL_FIRST_INTID);
}

/**
  把 EFI_STATUS 记为 MsiDoorbellStatus 的 Detail：错误状态保留错误类别，见
  MSI_DOORBELL_DETAIL_EFI_ERROR。
**/
STATIC
UINT32
MsiDoorbellEfiDetail (
  IN EFI_STATUS  Status
  )
{
  if (EFI_ERROR (Status)) {
    return MSI_DOORBELL_DETAIL_EFI_ERROR | (UINT32)(Status & ~MAX_BIT);
  }

  return (UINT32)Status;
}

/**
  逐槽写门铃字，检查 MCU 把门铃字写回 0 并使 SPI 挂起。先禁用这些 SPI，不会
  有中断送出；结束时它们保持禁用、不挂起。

  @param[in]  Mask  要测试的槽。

  @retval 0       所有槽正常。
  @retval Others  第一个异常的槽：MSI_DOORBELL_TEST_* << 16 | 槽号。
**/
STATIC
UINT32
MsiDoorbellSelfTest (
  IN UINT64  Mask
  )
{
  UINTN   Gicd;
  UINTN   Slot;
  UINTN   Doorbell;
  UINTN   RegOffset;
  UINT32  Intid;
  UINT32  Bit;
  UINT32  Refused;
  UINT32  Waited;
  UINT32  Result;

  Gicd = (UINTN)FixedPcdGet64 (PcdGicDistributorBase);

  for (Slot = 0; Slot < MSI_DOORBELL_SLOT_COUNT; Slot++) {
    if ((Mask & LShiftU64 (1, Slot)) == 0) {
      continue;
    }

    Intid     = MSI_DOORBELL_FIRST_INTID + (UINT32)Slot;
    RegOffset = (Intid / 32) * 4;
    Bit       = 1U << (Intid % 32);
    Doorbell  = MSI_DOORBELL_SLOT_FRAME (Slot) + MSI_DOORBELL_SLOT_DOORBELL;

    //
    // OS 配置之前 SPI 为电平触发：GICD_SETSPI_NSR 置起的挂起保持到写
    // GICD_CLRSPI_NSR 为止。
    //
    MmioWrite32 (Gicd + RK3588_GICD_ICENABLER + RegOffset, Bit);
    MmioWrite32 (Gicd + RK3588_GICD_CLRSPI_NSR, Intid);
    MmioWrite32 (Gicd + RK3588_GICD_ICPENDR + RegOffset, Bit);

    Refused = MsiDoorbellRead (MSI_DOORBELL_ST_REFUSED);
    MsiDoorbellWrite (Doorbell, Intid);

    Result = MSI_DOORBELL_TEST_NOT_CLEARED;
    for (Waited = 0; Waited < MSI_DOORBELL_TEST_TIMEOUT_US; Waited += MSI_DOORBELL_POLL_US) {
      if (MsiDoorbellRead (Doorbell) == 0) {
        if (MsiDoorbellRead (MSI_DOORBELL_ST_REFUSED) != Refused) {
          Result = MSI_DOORBELL_TEST_REFUSED;
          break;
        }

        Result = MSI_DOORBELL_TEST_NOT_PENDING;
        if ((MmioRead32 (Gicd + RK3588_GICD_ISPENDR + RegOffset) & Bit) != 0) {
          Result = 0;
          break;
        }
      }

      gBS->Stall (MSI_DOORBELL_POLL_US);
    }

    MmioWrite32 (Gicd + RK3588_GICD_CLRSPI_NSR, Intid);
    MmioWrite32 (Gicd + RK3588_GICD_ICPENDR + RegOffset, Bit);

    if (Result != 0) {
      DEBUG ((DEBUG_ERROR, "AcpiPlatform: MSI doorbell self-test failed at INTID %u (step %u)\n", Intid, Result));
      return (Result << 16) | (UINT32)Slot;
    }
  }

  return 0;
}

/**
  为 Mask 中的每个门铃槽在 MADT 末尾追加一个 GIC MSI Frame 结构。Frame 基址
  是槽页，OS 使用的 MSI 地址（基址 + 0x40）就是门铃字；置 SPI Count/Base
  Select，OS 从结构中取得唯一的 SPI，不读 Frame。

  MADT 变长，因此安装一份新的副本替换原表。

  @param[in]  Mask        要描述的槽。
  @param[out] FrameCount  加入的 Frame 数。

  @retval EFI_SUCCESS          MADT 已描述门铃。
  @retval EFI_ALREADY_STARTED  MADT 已有 GIC MSI Frame 或 GIC ITS 结构。
  @retval Others               MADT 保持不变。
**/
STATIC
EFI_STATUS
AcpiMadtAddMsiDoorbellFrames (
  IN  UINT64  Mask,
  OUT UINT32  *FrameCount
  )
{
  EFI_STATUS                            Status;
  EFI_ACPI_TABLE_PROTOCOL               *AcpiTableProtocol;
  EFI_ACPI_DESCRIPTION_HEADER           *Madt;
  EFI_ACPI_DESCRIPTION_HEADER           *NewMadt;
  EFI_ACPI_6_0_GIC_MSI_FRAME_STRUCTURE  *Frame;
  CONST UINT8                           *Entry;
  CONST UINT8                           *End;
  UINTN                                 Remaining;
  UINTN                                 Index;
  UINTN                                 Slot;
  UINTN                                 Count;
  UINTN                                 TableKey;
  UINTN                                 NewTableKey;

  Status = gBS->LocateProtocol (
                  &gEfiAcpiTableProtocolGuid,
                  NULL,
                  (VOID **)&AcpiTableProtocol
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Index  = 0;
  Status = AcpiLocateTableBySignature (
             mAcpiSdtProtocol,
             EFI_ACPI_6_0_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE,
             &Index,
             &Madt,
             &TableKey
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Madt->Length < sizeof (EFI_ACPI_6_0_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER)) {
    return EFI_VOLUME_CORRUPTED;
  }

  //
  // 每个中断控制器结构以 Type 与 Length 开头。
  //
  Entry = (CONST UINT8 *)Madt + sizeof (EFI_ACPI_6_0_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER);
  End   = (CONST UINT8 *)Madt + Madt->Length;
  while (Entry < End) {
    Remaining = (UINTN)(End - Entry);
    if ((Remaining < 2) || (Entry[1] < 2) || (Entry[1] > Remaining)) {
      return EFI_VOLUME_CORRUPTED;
    }

    if ((Entry[0] == EFI_ACPI_6_0_GIC_MSI_FRAME) || (Entry[0] == EFI_ACPI_6_0_GIC_ITS)) {
      return EFI_ALREADY_STARTED;
    }

    Entry += Entry[1];
  }

  Count = 0;
  for (Slot = 0; Slot < MSI_DOORBELL_SLOT_COUNT; Slot++) {
    if ((Mask & LShiftU64 (1, Slot)) != 0) {
      Count++;
    }
  }

  NewMadt = AllocateZeroPool (Madt->Length + Count * sizeof (EFI_ACPI_6_0_GIC_MSI_FRAME_STRUCTURE));
  if (NewMadt == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  CopyMem (NewMadt, Madt, Madt->Length);
  Frame = (EFI_ACPI_6_0_GIC_MSI_FRAME_STRUCTURE *)((UINT8 *)NewMadt + Madt->Length);
  for (Slot = 0; Slot < MSI_DOORBELL_SLOT_COUNT; Slot++) {
    if ((Mask & LShiftU64 (1, Slot)) == 0) {
      continue;
    }

    Frame->Type                = EFI_ACPI_6_0_GIC_MSI_FRAME;
    Frame->Length              = sizeof (EFI_ACPI_6_0_GIC_MSI_FRAME_STRUCTURE);
    Frame->GicMsiFrameId       = (UINT32)Slot;
    Frame->PhysicalBaseAddress = MSI_DOORBELL_BLOCK_BASE + MSI_DOORBELL_SLOT_FRAME (Slot);
    Frame->Flags               = EFI_ACPI_6_0_SPI_COUNT_BASE_SELECT;
    Frame->SPICount            = 1;
    Frame->SPIBase             = (UINT16)(MSI_DOORBELL_FIRST_INTID + Slot);
    Frame++;
  }

  NewMadt->Length += (UINT32)(Count * sizeof (EFI_ACPI_6_0_GIC_MSI_FRAME_STRUCTURE));
  AcpiUpdateChecksum ((UINT8 *)NewMadt, NewMadt->Length);

  Status = AcpiTableProtocol->InstallAcpiTable (
                                AcpiTableProtocol,
                                NewMadt,
                                NewMadt->Length,
                                &NewTableKey
                                );
  FreePool (NewMadt);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = AcpiTableProtocol->UninstallAcpiTable (AcpiTableProtocol, TableKey);
  if (EFI_ERROR (Status)) {
    AcpiTableProtocol->UninstallAcpiTable (AcpiTableProtocol, NewTableKey);
    return Status;
  }

  *FrameCount = (UINT32)Count;
  return EFI_SUCCESS;
}

/**
  把 AcpiDescribeMsiDoorbells () 的结果发布为易失变量 MsiDoorbellStatus
  （MSI_DOORBELL_STATUS_DATA）。
**/
STATIC
VOID
MsiDoorbellPublishStatus (
  IN CONST MSI_DOORBELL_STATUS_DATA  *Data
  )
{
  EFI_STATUS  Status;

  DEBUG ((
    Data->Status == MSI_DOORBELL_STATUS_ACTIVE ? DEBUG_INFO : DEBUG_ERROR,
    "AcpiPlatform: MSI doorbells: status %u, detail 0x%x, %u GIC MSI frames, MCU flags 0x%x, fault 0x%x\n",
    Data->Status,
    Data->Detail,
    Data->FrameCount,
    Data->McuFlags,
    Data->McuFault
    ));
  DEBUG ((
    DEBUG_INFO,
    "AcpiPlatform: MSI doorbells: STOP %d, SEAL %d, TF-A status %d flags 0x%x timeouts %u/%u, SRAM region 7 %u words changed (first 0x%x), previous boot %u words changed (first 0x%x, test word 0x%x)\n",
    Data->StopResult,
    Data->SealResult,
    Data->TfaResult,
    Data->TfaFlags,
    Data->StopTimeouts,
    Data->IdleTimeouts,
    Data->Sram7Changed,
    Data->Sram7First,
    Data->Sram7PrevChanged,
    Data->Sram7PrevFirst,
    Data->Sram7PrevTest
    ));

  Status = gRT->SetVariable (
                  L"MsiDoorbellStatus",
                  &gRK3588DxeFormSetGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  sizeof (*Data),
                  (VOID *)Data
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't set MsiDoorbellStatus. Status=%r\n", Status));
  }
}

/**
  调用 TF-A 的一个门铃 SiP 功能。

  @param[out] Args  调用后的寄存器，可为 NULL。

  @return  结果的低 32 位，按有符号数扩展：0、服务版本、SMC_UNK（-1）或
           MSI_DOORBELL_SIP_E_* 之一。
**/
STATIC
INT32
MsiDoorbellCallSip (
  IN  UINTN         Function,
  IN  UINTN         Arg1,
  IN  UINTN         Arg2,
  IN  UINTN         Arg3,
  IN  UINTN         Arg4,
  OUT ARM_SMC_ARGS  *Args OPTIONAL
  )
{
  ARM_SMC_ARGS  Regs;

  ZeroMem (&Regs, sizeof (Regs));
  Regs.Arg0 = Function;
  Regs.Arg1 = Arg1;
  Regs.Arg2 = Arg2;
  Regs.Arg3 = Arg3;
  Regs.Arg4 = Arg4;
  ArmCallSmc (&Regs);
  if (Args != NULL) {
    CopyMem (Args, &Regs, sizeof (Regs));
  }

  return (INT32)(UINT32)Regs.Arg0;
}

/**
  判断 VERSION 的返回值是否表示主版本为 1、次版本不低于 Minor 的服务。
**/
STATIC
BOOLEAN
MsiDoorbellHasVersion (
  IN INT32   Version,
  IN UINT32  Minor
  )
{
  return (Version >= 0) &&
         (((UINT32)Version >> 16) == MSI_DOORBELL_SVC_VERSION_MAJOR) &&
         (((UINT32)Version & 0xFFFF) >= Minor);
}

/**
  封闭门铃服务：此后 TF-A 拒绝启动 MCU。在本次启动的门铃决定作出之后调用
  （无论结果如何），早于任何第三方代码运行（EndOfDxe）。

  @return  SEAL 的返回值：0；不含本服务时为 SMC_UNK（-1）。
**/
STATIC
INT32
MsiDoorbellSeal (
  VOID
  )
{
  INT32  Result;

  Result = MsiDoorbellCallSip (MSI_DOORBELL_SIP_SEAL, 0, 0, 0, 0, NULL);
  if (Result != 0) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: MSI doorbell SEAL returned %d\n", Result));
  }

  return Result;
}

/**
  经 STATUS 查询 TF-A 中门铃服务的状态与错误计数，记入 Data。TF-A 仅在以
  RK3588_MSI_DOORBELL_RUNTIME_LOG=1 编译时输出运行时日志；这是 OS 中查看停止
  超时、总线空闲超时与 SRAM 区 7 读回结果的途径。

  @param[in]      Version  VERSION 的返回值。
  @param[in,out]  Data     MsiDoorbellStatus 的内容。
**/
STATIC
VOID
MsiDoorbellQueryTfa (
  IN     INT32                     Version,
  IN OUT MSI_DOORBELL_STATUS_DATA  *Data
  )
{
  ARM_SMC_ARGS  Args;

  if (!MsiDoorbellHasVersion (Version, MSI_DOORBELL_SVC_VERSION_STATUS_MINOR)) {
    Data->TfaResult = MSI_DOORBELL_TFA_NOT_QUERIED;
    return;
  }

  Data->TfaResult = MsiDoorbellCallSip (MSI_DOORBELL_SIP_STATUS, 0, 0, 0, 0, &Args);
  if (Data->TfaResult != 0) {
    return;
  }

  Data->TfaFlags     = (UINT32)Args.Arg1 & 0xFFFF;
  Data->Sram7Changed = ((UINT32)Args.Arg1 >> 16) & 0xFFFF;
  Data->StopTimeouts = (UINT32)Args.Arg2 & 0xFFFF;
  Data->IdleTimeouts = ((UINT32)Args.Arg2 >> 16) & 0xFFFF;
  Data->Sram7First   = (UINT32)Args.Arg3;
  if (MsiDoorbellHasVersion (Version, MSI_DOORBELL_SVC_VERSION_PREV_MINOR)) {
    Data->Sram7PrevFirst = (UINT32)Args.Arg4;
  }

  if (MsiDoorbellHasVersion (Version, MSI_DOORBELL_SVC_VERSION_PREV2_MINOR)) {
    Data->Sram7PrevChanged = (UINT32)Args.Arg5;
    Data->Sram7PrevTest    = (UINT32)Args.Arg6;
  }
}

/**
  设置项 AcpiMsiDoorbell 在本次启动开启门铃（RK3588Dxe 设置
  PcdAcpiMsiDoorbellThisBoot）且 GIC ITS 垫片没有开启时，把由 PMU Cortex-M0
  转发的 MSI 门铃描述给 OS。

  依次确认 TF-A 有门铃服务、预留门铃块、请 TF-A 启动 MCU、确认它在运行并能
  转发每个槽的门铃，此后才为每个槽在 MADT 中加入一个 GIC MSI Frame，并清除
  FADT 的 "MSI Not Supported"。MCU 可能已被启动之后，任何失败都先停止它；仅
  当 STOP 确认 MCU 已复位时才释放门铃块，否则门铃块保持预留。失败时 ACPI 表
  保持原样，OS 使用线中断。不发布 IORT，也不发布 GIC ITS 结构。

  取值为 "Next boot only" 时，RK3588Dxe 已把设置项改回关闭；仅在这一改动写入
  存储介质之后才启动 MCU，MCU 使启动停止响应时，下一次启动不再开启门铃。

  无论结果如何，返回前都封闭服务，再经 STATUS 记录 TF-A 的状态。

  ExitBootServices 之后门铃块保持预留，MCU 继续运行。

  @param[in]  ItsShimDescribed  ACPI 表描述了 GIC ITS 垫片。
**/
STATIC
VOID
AcpiDescribeMsiDoorbells (
  IN BOOLEAN  ItsShimDescribed
  )
{
  EFI_STATUS                         Status;
  MSI_DOORBELL_STATUS_DATA           Data;
  EFI_PHYSICAL_ADDRESS               Block;
  ROCKCHIP_NV_STORAGE_SYNC_PROTOCOL  *NvStorageSync;
  UINT64                             Mask;
  UINT32                             GicdTyper;
  UINT32                             Heartbeat;
  UINT32                             Waited;
  UINT32                             FrameCount;
  INT32                              Result;
  INT32                              Version;
  UINT8                              ThisBoot;

  ThisBoot = PcdGet8 (PcdAcpiMsiDoorbellThisBoot);
  if (ThisBoot == ACPI_MSI_DOORBELL_DISABLED) {
    MsiDoorbellSeal ();
    return;
  }

  ZeroMem (&Data, sizeof (Data));
  Data.BlockBase  = MSI_DOORBELL_BLOCK_BASE;
  Data.FirstIntid = MSI_DOORBELL_FIRST_INTID;

  //
  // 不含本服务的 BL31 返回 SMC_UNK（-1），START 无法把它与调用失败区分。
  // 1.1 起含 SEAL，1.2 起含 STATUS。
  //
  Version = MsiDoorbellCallSip (MSI_DOORBELL_SIP_VERSION, 0, 0, 0, 0, NULL);

  if (ItsShimDescribed || IsItsShimEnabledForThisBoot ()) {
    Data.Status = MSI_DOORBELL_STATUS_ITS_SHIM;
    goto Publish;
  }

  GicdTyper = MmioRead32 ((UINTN)FixedPcdGet64 (PcdGicDistributorBase) + RK3588_GICD_TYPER);
  if (((GicdTyper & RK3588_GICD_TYPER_MBIS) == 0) ||
      ((MSI_DOORBELL_FIRST_INTID + MSI_DOORBELL_SLOT_COUNT) > (RK3588_GICD_TYPER_ITLINES (GicdTyper) + 1) * 32))
  {
    Data.Status = MSI_DOORBELL_STATUS_NO_GIC_MBI;
    Data.Detail = GicdTyper;
    goto Publish;
  }

  if (!MsiDoorbellHasVersion (Version, MSI_DOORBELL_SVC_VERSION_MIN_MINOR)) {
    Data.Status = MSI_DOORBELL_STATUS_NO_SERVICE;
    Data.Detail = (UINT32)Version;
    goto Publish;
  }

  //
  // 变量存储在 SD 卡或 eMMC 上时，RK3588Dxe 的改动最早在 ReadyToBoot 才写
  // 盘；MCU 不得在此之前启动。RkFvbDxe 按请求写盘（变量存储在 SPI NOR 上
  // 时，每次改动都立即写入）。
  //
  if (ThisBoot == ACPI_MSI_DOORBELL_NEXT_BOOT) {
    Status = gBS->LocateProtocol (&gRockchipNvStorageSyncProtocolGuid, NULL, (VOID **)&NvStorageSync);
    if (!EFI_ERROR (Status)) {
      Status = NvStorageSync->Sync (NvStorageSync);
    }

    if (EFI_ERROR (Status)) {
      Data.Status = MSI_DOORBELL_STATUS_NOT_PERSISTED;
      Data.Detail = MsiDoorbellEfiDetail (Status);
      goto Publish;
    }
  }

  Block  = MSI_DOORBELL_BLOCK_BASE;
  Status = gBS->AllocatePages (
                  AllocateAddress,
                  EfiReservedMemoryType,
                  EFI_SIZE_TO_PAGES (MSI_DOORBELL_BLOCK_SIZE),
                  &Block
                  );
  if (EFI_ERROR (Status)) {
    Data.Status = MSI_DOORBELL_STATUS_NO_MEMORY;
    Data.Detail = MsiDoorbellEfiDetail (Status);
    goto Publish;
  }

  //
  // MCU 直接读写 DRAM。
  //
  ZeroMem ((VOID *)(UINTN)Block, MSI_DOORBELL_BLOCK_SIZE);
  WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)Block, MSI_DOORBELL_BLOCK_SIZE);

  Mask = MsiDoorbellSlotMask ();

  //
  // 失败的 START 可能已释放了 MCU 的复位（它没有按时报告运行）：释放门铃块
  // 之前先停止它。
  //
  Result = MsiDoorbellCallSip (
             MSI_DOORBELL_SIP_START,
             (UINTN)Block,
             MSI_DOORBELL_FIRST_INTID,
             MSI_DOORBELL_SLOT_COUNT,
             (UINTN)Mask,
             NULL
             );
  if (Result != 0) {
    Data.Status = MSI_DOORBELL_STATUS_SIP_ERROR;
    Data.Detail = (UINT32)Result;
    goto Stop;
  }

  for (Waited = 0; MsiDoorbellRead (MSI_DOORBELL_ST_SIGNATURE) != MSI_DOORBELL_SIGNATURE; Waited += 1000) {
    if (Waited >= MSI_DOORBELL_START_TIMEOUT_US) {
      Data.Status = MSI_DOORBELL_STATUS_NO_HEARTBEAT;
      Data.Detail = 1;
      goto Stop;
    }

    gBS->Stall (1000);
  }

  Heartbeat = MsiDoorbellRead (MSI_DOORBELL_ST_HEARTBEAT);
  gBS->Stall (1000);
  if (MsiDoorbellRead (MSI_DOORBELL_ST_HEARTBEAT) == Heartbeat) {
    Data.Status = MSI_DOORBELL_STATUS_NO_HEARTBEAT;
    Data.Detail = 2;
    goto Stop;
  }

  Data.Detail = MsiDoorbellSelfTest (Mask);
  if (Data.Detail != 0) {
    Data.Status = MSI_DOORBELL_STATUS_SELF_TEST;
    goto Stop;
  }

  Status = AcpiMadtAddMsiDoorbellFrames (Mask, &FrameCount);
  if (EFI_ERROR (Status)) {
    Data.Status = (Status == EFI_ALREADY_STARTED) ? MSI_DOORBELL_STATUS_BAD_CONFIG : MSI_DOORBELL_STATUS_MADT_ERROR;
    Data.Detail = MsiDoorbellEfiDetail (Status);
    goto Stop;
  }

  AcpiFadtClearMsiNotSupported ();
  mMsiDoorbellFrameCount = FrameCount;
  Data.Status            = MSI_DOORBELL_STATUS_ACTIVE;
  Data.FrameCount        = FrameCount;
  Data.McuFlags          = MsiDoorbellRead (MSI_DOORBELL_ST_FLAGS);
  goto Publish;

Stop:
  Data.McuFlags   = MsiDoorbellRead (MSI_DOORBELL_ST_FLAGS);
  Data.McuFault   = MsiDoorbellRead (MSI_DOORBELL_ST_FAULT);
  Data.StopResult = MsiDoorbellCallSip (MSI_DOORBELL_SIP_STOP, 0, 0, 0, 0, NULL);
  if (Data.StopResult == 0) {
    gBS->FreePages (Block, EFI_SIZE_TO_PAGES (MSI_DOORBELL_BLOCK_SIZE));
  } else {
    //
    // TF-A 没有复位 MCU，MCU 可能仍在访问门铃块：门铃块保持
    // EfiReservedMemoryType，OS 不使用这段内存。
    //
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: MSI doorbell STOP returned %d, block kept reserved\n", Data.StopResult));
  }

Publish:
  Data.SealResult = MsiDoorbellSeal ();
  MsiDoorbellQueryTfa (Version, &Data);
  MsiDoorbellPublishStatus (&Data);
}

/**
  已安装的、具有给定签名的 ACPI 表的 CRC32。

  @return  CRC32；没有该表时为 0。
**/
STATIC
UINT32
AcpiTableCrc32 (
  IN UINT32  Signature
  )
{
  EFI_STATUS                   Status;
  EFI_ACPI_DESCRIPTION_HEADER  *Table;
  UINTN                        TableKey;
  UINTN                        Index;
  UINT32                       Crc;

  Index  = 0;
  Status = AcpiLocateTableBySignature (mAcpiSdtProtocol, Signature, &Index, &Table, &TableKey);
  if (EFI_ERROR (Status)) {
    return 0;
  }

  Status = gBS->CalculateCrc32 (Table, Table->Length, &Crc);
  if (EFI_ERROR (Status)) {
    return 0;
  }

  return Crc;
}

/**
  发布 FACS，其 Hardware Signature 随 MSI 门铃与 GIC ITS 垫片变化。仅以门
  铃编译（RK3588_MSI_DOORBELL）的固件发布；其它编译配置不发布 FACS，硬件精简
  的 ACPI 平台可以省略它。

  休眠的 OS 保留它写入设备的 MSI 地址。恢复所在的启动描述了不同的中断控制器
  （门铃或 ITS 垫片设置项改变、MCU 没有启动、自检失败）时，这些设备写入的地
  址无人转发。ACPI 6.5 第 5.2.10 节让 OS 据 Hardware Signature 的变化判断不应
  恢复。Windows on Arm 是否这样处理未确认。

  在门铃与 ITS 垫片的决定作出之后调用：此后直到 ExitBootServices，MADT 与
  IORT 不再改变。签名覆盖已安装的 MADT 与 IORT、ITS 垫片是否被描述、垫片是否
  驻留在 EL2、门铃 Frame（Frame 数、首个 INTID、门铃块基址与槽掩码；没有时为
  0）以及 PCIe ECAM 兼容设置；ECAM 兼容设置决定 ExitBootServices 时如何调整
  MCFG，垫片开启时还决定如何调整 IORT 的 ID 映射。配置相同的两次启动之间可能
  变化的表（例如 BGRT 的图像地址）不纳入，以免签名在这样的启动之间改变。
  AcpiTableDxe 把 FADT 的 FIRMWARE_CTRL（4 GB 以上时为 X_FIRMWARE_CTRL）指向
  已安装的 FACS。

  @param[in]  ItsShimDescribed  ACPI 表描述了 GIC ITS 垫片。
**/
STATIC
VOID
AcpiInstallMsiDoorbellFacs (
  IN BOOLEAN  ItsShimDescribed
  )
{
  EFI_STATUS                                    Status;
  EFI_ACPI_TABLE_PROTOCOL                       *AcpiTableProtocol;
  EFI_ACPI_6_5_FIRMWARE_ACPI_CONTROL_STRUCTURE  Facs;
  MSI_DOORBELL_HW_SIGNATURE                     Signature;
  UINT32                                        Crc;
  UINTN                                         TableKey;

  ZeroMem (&Signature, sizeof (Signature));
  Signature.MadtCrc          = AcpiTableCrc32 (EFI_ACPI_6_0_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE);
  Signature.IortCrc          = AcpiTableCrc32 (EFI_ACPI_6_2_IO_REMAPPING_TABLE_SIGNATURE);
  Signature.ItsShimDescribed = ItsShimDescribed ? 1 : 0;
  Signature.ItsShimResident  = IsItsShimActive () ? 1 : 0;
  Signature.EcamCompatMode   = PcdGet32 (PcdAcpiPcieEcamCompatMode);

  if (mMsiDoorbellFrameCount != 0) {
    Signature.FrameCount = mMsiDoorbellFrameCount;
    Signature.FirstIntid = MSI_DOORBELL_FIRST_INTID;
    Signature.BlockBase  = MSI_DOORBELL_BLOCK_BASE;
    Signature.SlotMask   = MsiDoorbellSlotMask ();
  }

  Status = gBS->CalculateCrc32 (&Signature, sizeof (Signature), &Crc);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't compute the FACS signature. Status=%r\n", Status));
    return;
  }

  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiTableProtocol);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't locate the ACPI table protocol. Status=%r\n", Status));
    return;
  }

  ZeroMem (&Facs, sizeof (Facs));
  Facs.Signature         = EFI_ACPI_6_5_FIRMWARE_ACPI_CONTROL_STRUCTURE_SIGNATURE;
  Facs.Length            = sizeof (Facs);
  Facs.HardwareSignature = Crc;
  Facs.Version           = EFI_ACPI_6_5_FIRMWARE_ACPI_CONTROL_STRUCTURE_VERSION;

  Status = AcpiTableProtocol->InstallAcpiTable (AcpiTableProtocol, &Facs, sizeof (Facs), &TableKey);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't install the FACS. Status=%r\n", Status));
    return;
  }

  DEBUG ((
    DEBUG_INFO,
    "AcpiPlatform: FACS Hardware Signature 0x%08x (MADT 0x%08x, IORT 0x%08x, ITS shim %u/%u, %u MSI doorbell frames)\n",
    Crc,
    Signature.MadtCrc,
    Signature.IortCrc,
    Signature.ItsShimDescribed,
    Signature.ItsShimResident,
    mMsiDoorbellFrameCount
    ));
}

/**
  查找具有根桥的 PCIe 段。
**/
STATIC
VOID
GetInitializedPcieSegments (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            Index;
  EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL  *RootBridgeIo;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiPciRootBridgeIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiPciRootBridgeIoProtocolGuid, (VOID **)&RootBridgeIo);
    if (!EFI_ERROR (Status) && (RootBridgeIo->SegmentNumber < NUM_PCIE_CONTROLLER)) {
      mPcieInitializedSegments |= 1U << RootBridgeIo->SegmentNumber;
    }
  }

  FreePool (Handles);
}

STATIC
VOID
EFIAPI
NotifyEndOfDxeEvent (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS       Status;
  UINTN            TableKey;
  UINTN            TableIndex;
  EFI_ACPI_HANDLE  TableHandle;

  Status = gBS->LocateProtocol (
                  &gEfiAcpiSdtProtocolGuid,
                  NULL,
                  (VOID **)&mAcpiSdtProtocol
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't locate gEfiAcpiSdtProtocolGuid! Status=%r\n", Status));
    return;
  }

  GetInitializedPcieSegments ();

  Status = LocateAndInstallAcpiFromFvConditional (&mAcpiTableFile, NULL);
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_WARN,
      "AcpiPlatform: Failed to install firmware ACPI as config table. Status=%r\n",
      Status
      ));
  }

  mItsShimActive = IsItsShimActive () && AcpiDescribeItsShim ();

  //
  // 先作出门铃决定（并封闭服务），再发布 FACS：其 Hardware Signature 覆盖此
  // 后不再改变的 MADT 与 IORT。
  //
  if (FixedPcdGetBool (PcdAcpiMsiDoorbellSupported)) {
    AcpiDescribeMsiDoorbells (mItsShimActive);
    AcpiInstallMsiDoorbellFacs (mItsShimActive);
  }

  TableIndex = 0;
  Status     = AcpiLocateTableBySignature (
                 mAcpiSdtProtocol,
                 EFI_ACPI_6_3_DIFFERENTIATED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE,
                 &TableIndex,
                 &mDsdtTable,
                 &TableKey
                 );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't locate ACPI DSDT table!\n", __func__));
    return;
  }

  Status = mAcpiSdtProtocol->OpenSdt (TableKey, &TableHandle);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AcpiPlatform: Couldn't open ACPI DSDT table!\n", __func__));
    mAcpiSdtProtocol->Close (TableHandle);
    return;
  }

  AcpiDsdtFixupStatus (mAcpiSdtProtocol, TableHandle);

  mAcpiSdtProtocol->Close (TableHandle);
}

/**
  对 MCFG 以设备偏移加单条总线描述的段，关闭其 CFG1 窗口
  （iATU 区域 1：总线 2 及以上）。

  OS 扫描该总线上的 32 个设备。
  OS 编号中的设备 d 位于 base + 0x8000 + d * 32 KB：
  - 设备 0 是 CFG0 窗口（iATU 区域 0，64 KB：总线 1 的设备 0 与 1）中
    总线 1 的设备 1，端点在此应答。
  - 设备 1-30 是总线 1 的设备 2-31，没有 iATU 区域覆盖。
  - 设备 31 位于 base + 1 MB，即 CFG1 窗口的起点（总线 2，设备 0）。
    因此，对它的访问以 Type 1 配置请求发给端点。
  端点必须把 Type 1 请求作为 Unsupported Request 处理（PCIe Base Specification，
  Configuration Request Routing Rules），Radxa ROCK 5T 上的 NVMe 与 Wi-Fi 控制器均如此。
  RTL8125 则返回其部分寄存器（读回的 vendor ID 与 device ID 是其 MAC 地址的字节）。
  因此，OS 每次重新扫描总线（设备重新扫描、从休眠恢复）时，
  都会加入一个不存在的设备。
  这种模式下 OS 无法访问第二条总线，
  因此启动之后没有任何访问需要 CFG1。
  关闭 CFG1 后，OS 的设备 31 与设备 1-30 一样读为全 1。

  仅用于主桥库已初始化的控制器：其他控制器的 DBI 可能没有时钟。
  本函数在 ExitBootServices 时调用，因此不分配内存。

  @param[in]  Segment  PCIe 段。
**/
STATIC
VOID
PcieHideCfg1Window (
  IN UINTN  Segment
  )
{
  if ((mPcieInitializedSegments & (1U << Segment)) == 0) {
    return;
  }

  MmioAnd32 (
    PCIE_DBI_BASE (Segment) + IATU_REGION_CTRL_OUTBOUND (1) + IATU_REGION_CTRL_2_OFF,
    (UINT32)~IATU_ENABLE
    );
}

STATIC
EFI_STATUS
EFIAPI
AcpiFixupPcieEcam (
  IN EXIT_BOOT_SERVICES_OS_TYPE  OsType
  )
{
  EFI_STATUS                   Status;
  UINTN                        Index;
  RK3588_MCFG_TABLE            *McfgTable;
  EFI_ACPI_DESCRIPTION_HEADER  *FadtTable;
  UINTN                        TableKey;
  UINT32                       PcieEcamMode;
  UINT8                        PcieBusMin;
  UINT8                        PcieBusMax;
  BOOLEAN                      PcieBusOffset;
  BOOLEAN                      McfgDeviceFiltering;
  BOOLEAN                      McfgSplitConfigSpaces;

  Index  = 0;
  Status = AcpiLocateTableBySignature (
             mAcpiSdtProtocol,
             EFI_ACPI_6_4_PCI_EXPRESS_MEMORY_MAPPED_CONFIGURATION_SPACE_BASE_ADDRESS_DESCRIPTION_TABLE_SIGNATURE,
             &Index,
             (EFI_ACPI_DESCRIPTION_HEADER **)&McfgTable,
             &TableKey
             );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "AcpiPlatform: Couldn't locate ACPI MCFG table! Status=%r\n",
      Status
      ));
    return Status;
  }

  PcieEcamMode = PcdGet32 (PcdAcpiPcieEcamCompatMode);

  if (PcieEcamMode == ACPI_PCIE_ECAM_COMPAT_MODE_AUTO) {
    switch (OsType) {
      case ExitBootServicesOsWindows:
        PcieEcamMode = ACPI_PCIE_ECAM_COMPAT_MODE_NXPMX6;
        break;
      case ExitBootServicesOsLinux:
        PcieEcamMode = ACPI_PCIE_ECAM_COMPAT_MODE_GRAVITON;
        break;
      default:
        PcieEcamMode = ACPI_PCIE_ECAM_COMPAT_MODE_SINGLE_DEV;
        break;
    }
  }

  if (mItsShimActive && (PcieEcamMode == ACPI_PCIE_ECAM_COMPAT_MODE_NXPMX6)) {
    //
    // ITS 按 requester ID 区分设备，IORT 按各段不同的总线范围映射。
    // 因此，各段须保持各自的总线范围。
    //
    PcieEcamMode = ACPI_PCIE_ECAM_COMPAT_MODE_SINGLE_DEV;
  }

  switch (PcieEcamMode) {
    case ACPI_PCIE_ECAM_COMPAT_MODE_NXPMX6:
      //
      // This workaround ought to filter duplicate devices on the primary
      // and secondary buses, but it appears that recent Windows versions
      // only do so for bus numbers 0 and 1.
      // Not all segments start at bus 0 anymore, since they need to be made
      // distinct to the SMMU & ITS (see Rk3588Pcie.h). However, these features
      // can't be enabled in Windows anyway, so we'll disable the bus offset and
      // let it reassign bus numbers from 0.
      // It's possible to enable PcieBusOffset by disabling McfgDeviceFiltering,
      // but this will hide the root port and may cause the system to lock-up
      // with certain endpoints that have broken CFG0 filtering.
      //
      PcieBusOffset         = FALSE;
      McfgDeviceFiltering   = !PcieBusOffset;
      McfgSplitConfigSpaces = TRUE;

      Index  = 0;
      Status = AcpiLocateTableBySignature (
                 mAcpiSdtProtocol,
                 EFI_ACPI_6_3_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE,
                 &Index,
                 &FadtTable,
                 &TableKey
                 );
      if (EFI_ERROR (Status)) {
        DEBUG ((
          DEBUG_ERROR,
          "AcpiPlatform: Couldn't locate ACPI FADT table! Status=%r\n",
          Status
          ));
        return Status;
      }

      CopyMem (FadtTable->OemId, "NXPMX6", sizeof (FadtTable->OemId));
      AcpiUpdateChecksum ((UINT8 *)FadtTable, FadtTable->Length);
      break;

    case ACPI_PCIE_ECAM_COMPAT_MODE_GRAVITON:
      PcieBusOffset         = TRUE;
      McfgDeviceFiltering   = TRUE;
      McfgSplitConfigSpaces = FALSE;

      CopyMem (McfgTable->Header.Header.OemId, "AMAZON", sizeof (McfgTable->Header.Header.OemId));
      McfgTable->Header.Header.OemTableId = SIGNATURE_64 ('G', 'R', 'A', 'V', 'I', 'T', 'O', 'N');
      break;

    default: // ACPI_PCIE_ECAM_COMPAT_MODE_SINGLE_DEV
      PcieBusOffset         = TRUE;
      McfgDeviceFiltering   = FALSE;
      McfgSplitConfigSpaces = FALSE;
      break;
  }

  PcieBusMin = 0;
  PcieBusMax = PCIE_BUS_COUNT - 1;

  if (!McfgDeviceFiltering) {
    //
    // Skip the primary bus as it only spans a single function (root port)
    // and the remaining DBI region has to be filtered out.
    //
    PcieBusMin = 1;

    if (!McfgSplitConfigSpaces) {
      //
      // It's not possible to have more than a single bus due to the
      // the device offset workaround below.
      //
      PcieBusMax = PcieBusMin;
    }
  }

  for (Index = 0; Index < NUM_PCIE_CONTROLLER; Index++) {
    McfgTable->ConfigSpaces[0][Index].PciSegmentGroupNumber = Index;
    McfgTable->ConfigSpaces[0][Index].BaseAddress           = PCIE_CFG_BASE (Index) + PCIE_BUS_BASE_OFFSET (Index);
    McfgTable->ConfigSpaces[0][Index].StartBusNumber        = PcieBusMin;
    McfgTable->ConfigSpaces[0][Index].EndBusNumber          = PcieBusMax;

    if (PcieBusOffset) {
      McfgTable->ConfigSpaces[0][Index].BaseAddress    -= PCIE_BUS_BASE_OFFSET (Index);
      McfgTable->ConfigSpaces[0][Index].StartBusNumber += PCIE_BUS_BASE (Index);
      McfgTable->ConfigSpaces[0][Index].EndBusNumber   += PCIE_BUS_BASE (Index);
    }

    if (McfgSplitConfigSpaces) {
      McfgTable->ConfigSpaces[1][Index].PciSegmentGroupNumber = McfgTable->ConfigSpaces[0][Index].PciSegmentGroupNumber;
      McfgTable->ConfigSpaces[1][Index].StartBusNumber        = McfgTable->ConfigSpaces[0][Index].StartBusNumber;

      if (McfgDeviceFiltering) {
        //
        // The OS is expected to filter devices on the primary and secondary
        // buses, so we can expose the root port in this entry (primary bus)
        // and remaining buses in the first entry.
        //
        McfgTable->ConfigSpaces[1][Index].BaseAddress  = PCIE_DBI_BASE (Index);
        McfgTable->ConfigSpaces[1][Index].EndBusNumber = McfgTable->ConfigSpaces[1][Index].StartBusNumber;

        McfgTable->ConfigSpaces[0][Index].StartBusNumber += 1;
      } else {
        //
        // The OS will not filter devices on any bus, so we can't expose
        // the root port. Use this entry for buses following secondary and
        // limit the first entry to the secondary bus only, so the device
        // offset workaround below can work.
        //
        McfgTable->ConfigSpaces[1][Index].BaseAddress     = McfgTable->ConfigSpaces[0][Index].BaseAddress;
        McfgTable->ConfigSpaces[1][Index].StartBusNumber += 1;
        McfgTable->ConfigSpaces[1][Index].EndBusNumber    = McfgTable->ConfigSpaces[0][Index].EndBusNumber;

        McfgTable->ConfigSpaces[0][Index].EndBusNumber = McfgTable->ConfigSpaces[0][Index].StartBusNumber;
      }
    }

    if (!McfgDeviceFiltering &&
        ((PcdGet32 (PcdPcieEcamCompliantSegmentsMask) & (1 << Index)) == 0))
    {
      McfgTable->ConfigSpaces[0][Index].BaseAddress += 0x8000;
      if (mItsShimActive) {
        AcpiIortMapToDevice1 (Index, McfgTable->ConfigSpaces[0][Index].StartBusNumber);
      }

      if (!McfgSplitConfigSpaces) {
        PcieHideCfg1Window (Index);
      }
    }
  }

  if (!McfgSplitConfigSpaces) {
    McfgTable->Header.Header.Length = OFFSET_OF (RK3588_MCFG_TABLE, ConfigSpaces[1]);
  }

  AcpiUpdateChecksum ((UINT8 *)McfgTable, McfgTable->Header.Header.Length);

  AcpiUpdateSdtNameInteger (mDsdtTable, "PBMI", PcieBusMin);
  AcpiUpdateSdtNameInteger (mDsdtTable, "PBMA", PcieBusMax);
  AcpiUpdateSdtNameInteger (mDsdtTable, "PBOF", PcieBusOffset);

  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
AcpiPlatformExitBootServicesOsHandler (
  IN EXIT_BOOT_SERVICES_OS_CONTEXT  *Context
  )
{
  EXIT_BOOT_SERVICES_OS_TYPE  OsType = Context->OsType;

  if ((mAcpiSdtProtocol == NULL) || (mDsdtTable == NULL)) {
    return;
  }

  //
  // Hide EHCI PNP ID for Windows to avoid binding to the inbox driver,
  // which by default uses atomics on uncached memory and would crash
  // the system.
  //
  if (OsType == ExitBootServicesOsWindows) {
    AcpiUpdateSdtNameInteger (mDsdtTable, "EHID", 0);
  }

  //
  // If the boot device is SDMMC, mark the slot as non-removable.
  // This allows Windows to create a page file on it.
  //
  if (mIsSdmmcBoot) {
    AcpiUpdateSdtNameInteger (mDsdtTable, "SDRM", 0);
  }

  //
  // Keep ACPI fan control off the fan when it is disabled in setup.
  //
  if (PcdGet32 (PcdCoolingFanState) != COOLING_FAN_STATE_ENABLED) {
    AcpiUpdateSdtNameInteger (mDsdtTable, "FANE", 0);
  }

  AcpiFixupPcieEcam (OsType);

  AcpiUpdateChecksum ((UINT8 *)mDsdtTable, mDsdtTable->Length);
}

STATIC
BOOLEAN
IsDeviceSdmmc (
  IN EFI_HANDLE  Handle
  )
{
  EFI_STATUS                         Status;
  EFI_DEVICE_PATH_PROTOCOL           *DevicePath;
  EFI_HANDLE                         DeviceHandle;
  NON_DISCOVERABLE_DEVICE            *Device;
  EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR  *Descriptor;

  DevicePath = DevicePathFromHandle (Handle);

  if (  (DevicePath == NULL)
     || (DevicePath->Type != HARDWARE_DEVICE_PATH)
     || (DevicePath->SubType != HW_VENDOR_DP))
  {
    return FALSE;
  }

  Status = gBS->LocateDevicePath (
                  &gEdkiiNonDiscoverableDeviceProtocolGuid,
                  &DevicePath,
                  &DeviceHandle
                  );
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  Status = gBS->HandleProtocol (
                  DeviceHandle,
                  &gEdkiiNonDiscoverableDeviceProtocolGuid,
                  (VOID **)&Device
                  );
  if (EFI_ERROR (Status)) {
    return FALSE;
  }

  Descriptor = &Device->Resources[0];

  if ((Descriptor->Desc != ACPI_ADDRESS_SPACE_DESCRIPTOR) ||
      (Descriptor->ResType != ACPI_ADDRESS_SPACE_TYPE_MEM))
  {
    return FALSE;
  }

  return Descriptor->AddrRangeMin == PcdGet32 (PcdRkSdmmcBaseAddress);
}

STATIC  VOID  *mLoadedImageEventRegistration;

STATIC
VOID
EFIAPI
NotifyLoadedImage (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 *Handles;
  UINTN                      HandleCount;
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;

  while (TRUE) {
    Status = gBS->LocateHandleBuffer (
                    ByRegisterNotify,
                    NULL,
                    mLoadedImageEventRegistration,
                    &HandleCount,
                    &Handles
                    );
    if (EFI_ERROR (Status)) {
      if (Status != EFI_NOT_FOUND) {
        DEBUG ((
          DEBUG_ERROR,
          "AcpiPlatform: Failed to locate gEfiLoadedImageProtocolGuid. Status=%r\n",
          Status
          ));
      }

      break;
    }

    ASSERT (HandleCount == 1);

    Status = gBS->HandleProtocol (
                    Handles[0],
                    &gEfiLoadedImageProtocolGuid,
                    (VOID **)&LoadedImage
                    );
    FreePool (Handles);
    if (EFI_ERROR (Status)) {
      DEBUG ((
        DEBUG_ERROR,
        "AcpiPlatform: Failed to get gEfiLoadedImageProtocolGuid. Status=%r\n",
        Status
        ));
      break;
    }

    if (LoadedImage->DeviceHandle == NULL) {
      continue;
    }

    //
    // If the last image was loaded from SDMMC, then assume that's
    // the boot device.
    //
    mIsSdmmcBoot = IsDeviceSdmmc (LoadedImage->DeviceHandle);
  }
}

STATIC
VOID
EFIAPI
NotifyReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  gBS->CloseEvent (Event);

  EfiCreateProtocolNotifyEvent (
    &gEfiLoadedImageProtocolGuid,
    TPL_CALLBACK,
    NotifyLoadedImage,
    NULL,
    &mLoadedImageEventRegistration
    );
}

EFI_STATUS
EFIAPI
AcpiPlatformDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                             Status;
  EFI_EVENT                              Event;
  EXIT_BOOT_SERVICES_OS_NOTIFY_PROTOCOL  *ExitBootServicesOsNotify;

  if ((PcdGet32 (PcdConfigTableMode) & CONFIG_TABLE_MODE_ACPI) == 0) {
    DEBUG ((DEBUG_WARN, "AcpiPlatform: ACPI support is disabled by the settings.\n"));
    return EFI_UNSUPPORTED;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,                  // Type
                  TPL_CALLBACK,                       // NotifyTpl
                  NotifyEndOfDxeEvent,                // NotifyFunction
                  NULL,                               // NotifyContext
                  &gEfiEndOfDxeEventGroupGuid,        // EventGroup
                  &Event                              // Event
                  );
  ASSERT_EFI_ERROR (Status);

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,                  // Type
                  TPL_CALLBACK,                       // NotifyTpl
                  NotifyReadyToBoot,                  // NotifyFunction
                  NULL,                               // NotifyContext
                  &gEfiEventReadyToBootGuid,          // EventGroup
                  &Event                              // Event
                  );
  ASSERT_EFI_ERROR (Status);

  Status = gBS->LocateProtocol (
                  &gExitBootServicesOsNotifyProtocolGuid,
                  NULL,
                  (VOID **)&ExitBootServicesOsNotify
                  );
  ASSERT_EFI_ERROR (Status);
  if (!EFI_ERROR (Status)) {
    Status = ExitBootServicesOsNotify->RegisterHandler (
                                         ExitBootServicesOsNotify,
                                         AcpiPlatformExitBootServicesOsHandler
                                         );
    ASSERT_EFI_ERROR (Status);
  }

  return EFI_SUCCESS;
}
