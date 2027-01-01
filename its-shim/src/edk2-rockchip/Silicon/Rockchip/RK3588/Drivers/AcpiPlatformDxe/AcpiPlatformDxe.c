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
#include <AcpiHelperMacros.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/ItsShimLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <AcpiTables.h>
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
