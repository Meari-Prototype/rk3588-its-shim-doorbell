# EL2 shim for the RK3588 GIC ITS (`ItsShimLib`)

This library lets an operating system that does not know about Rockchip
erratum 3588001 use the GIC-600 ITS of the RK3588, and with it PCIe MSI and
MSI-X. It installs a small resident EL2 component in SEC, runs UEFI and the
OS at EL1, and stands between the OS and the GIC: it traps the ITS and
Redistributor programming registers through stage 2 translation, rewrites
the memory attributes the OS programs, and does the cache maintenance the
OS does not do.

It is optional and off by default. It was written for, and has only been
tested on, the Radxa ROCK 5T. The rest of this document gives the reasons
for each design choice, the evidence behind it, and the limits.

References are listed at the end ([GIC], [ARM], [PSCI] and so on); a page
number is the page of the PDF named there.

## 1. The problem

### 1.1 The hardware

- The RK3588 TRM states in section 11.1 ([RKTRM] page 1312): "According to
  the design of SOC, only support Non-shareable attribute of accesses to the
  LPI tables". The ITS and the Redistributors read and write their tables
  (command queue, device, collection, ITT, LPI property and pending tables)
  without snooping the CPU caches.
- The cacheability and shareability fields of `GITS_CBASER`,
  `GITS_BASER<n>`, `GICR_PROPBASER` and `GICR_PENDBASER` accept every value
  and read it back unchanged, Inner Shareable Write-Back included (measured
  on the board from the UEFI Shell). The architecture allows a fixed value
  ("It is IMPLEMENTATION DEFINED whether this field has a fixed value or can
  be programmed by software", [GIC] 12.19.1 and 12.19.2, pages 811 and 814;
  likewise 12.11.30 and 12.11.31 for the Redistributor), which would tell
  software about the restriction; this implementation does not use it, so
  software can't find out from the GIC.
- `GICR_TYPER.DirectLPI` is 0 (logged at every installation:
  `GICR_TYPER = 0x21`), so changes to the LPI property table take effect
  only through ITS commands (`INV`, `INVALL`, `MAPTI`...).
- Linux handles this as Rockchip erratum 3588001
  (`CONFIG_ROCKCHIP_ERRATUM_3588001`, `its_enable_rk3588001()` in
  `drivers/irqchip/irq-gic-v3-its.c`, [LINUX]): it programs the tables
  Non-shareable and Inner Non-cacheable and cleans the data cache to the
  point of coherency wherever it hands memory to the GIC: every command
  (`its_flush_cmd()`), the property table at allocation and at every
  configuration change (`its_setup_lpi_prop_table()`, `lpi_write_config()`),
  the ITS tables at allocation (`its_setup_baser()`,
  `its_alloc_table_entry()`), the pending tables (`its_allocate_pending_table()`)
  and each ITT (`its_create_device()`).

### 1.2 What Windows does

Windows (build 26100) behaves as follows, as observed in the board tests
in section 13:

| | Behaviour |
|---|---|
| W1 | Programs `GITS_CBASER`/`GITS_BASER<n>` and `GICR_PROPBASER`/`GICR_PENDBASER` as Inner Shareable, Inner and Outer Write-Back. |
| W2 | Reads the registers back and stops with bug check 0x5C unless InnerCache reads as Write-Back (and OuterCache as 0 or Write-Back). Shareability is never read back. There is no fallback to Non-cacheable tables. |
| W3 | Allocates every table and the command queue cacheable, zeroes them through that mapping, and has no cache maintenance anywhere in its GIC code. |
| W4 | After writing commands it polls `GITS_CREADR` until it reaches `GITS_CWRITER`, at high IRQL, with no timeout and without looking at `GITS_CREADR.Stalled`. |
| W5 | Requires `GITS_CTLR.Enabled = 0`, all `GITS_BASER<n>.Valid = 0` and `GICR_CTLR.EnableLPIs = 0` when it takes over, and an IORT whose ITS IDs match the MADT. |
| W6 | Accesses the GIC registers with single-register `LDR`/`STR`, 32 or 64 bits wide. |

So the attributes can't simply be forced to Non-cacheable in hardware
(W2), and the maintenance can't be left to Windows (W3).

### 1.3 What happens without the shim's maintenance

The test build described in section 13.3 can switch off each part of the
shim. With command queue maintenance off, Windows' first ITS command (a
`MAPC` at `GITS_CREADR` offset 0) stalls ITS0: `GITS_CREADR.Stalled = 1`,
and the ITS error record (GIC-600 RAS record 13) reports syndrome
`0x010200` while the CPU wrote command number `0x09`. Windows then polls
`GITS_CREADR` forever (W4); the board stays at the firmware logo.

Causal check: in that state the test build cleans the 32 bytes of the
command to DRAM and writes `GITS_CWRITER` with `Retry` set ([GIC] 12.19.5,
page 819: "Restarts the processing of commands by the ITS if it stalled
because of a command error"). `GITS_CREADR` then moves from 0 (Stalled = 1)
to 0x20 (Stalled = 0) within 10 ms: the same command executes once it is in
DRAM. The ITS had read a stale copy.

### 1.4 Why EL2

Windows can't be changed, and the GIC has no setting that makes it
coherent. The only layer between Windows and the GIC registers is the
hypervisor level: stage 2 translation can make the register pages fault,
and an EL2 handler can emulate the accesses, change what reaches the
hardware, and do the maintenance before the GIC acts. The cost is that EL2
is taken: no other hypervisor (Hyper-V, KVM) can run while the shim is
active (section 14).

## 2. Overview

```
                     reset
                       |
    TF-A (EL3)  --->  SEC (EL2, MMU off)
                       |  ItsShimInstall(): read ItsShimMode, check the GIC is idle,
                       |  build EL2 and stage 2 tables, ERET to EL1
                       v
    UEFI PEI/DXE, OS loader, OS  (EL1, stage 2 on)
        |  access to a trapped GIC page        |  SMC (PSCI)          |  HVC, or SMC of
        v                                      v                      v  owning entity 6
    EL2 shim: emulate, rewrite attributes,  follow CPU_ON/suspend   vendor calls
              clean/invalidate caches        entry points
        |                                      |
        v                                      v
    GIC-600 (ITS0, ITS1, Redistributors)     TF-A (EL3)
```

Source files:

| File | Contents |
|---|---|
| `ItsShimInstall.c` | Installation in SEC, EL2 and stage 2 tables, per core EL2 set-up, the HOB for DXE. |
| `ItsShimTrap.c` | Trap handling: MMIO emulation, cache maintenance, PSCI, hypervisor calls, panic. |
| `ItsShimDecode.c/.h` | A64 load/store decoder for traps without a syndrome (ESR ISV = 0). |
| `AArch64/ItsShimVectors.S` | EL2 vectors, the switch to EL1, the PSCI entry points, the SMC forwarder. |
| `ItsShimInternal.h` | Layout, register values, log and panic codes. |
| `Include/Library/ItsShimLib.h` | Interface for the platform: mode variable, memory, HOB. |

Outside the library: `PlatformLib/Rk3588Mem.c` reserves the memory and
publishes the HOB, `AcpiPlatformDxe` adds IORT and MADT ITS entries,
`RK3588Dxe` provides the setup option, publishes why the shim does or does
not run (`ItsShimStatus`, section 11.1), reports a previous panic, and at
ExitBootServices asks the shim to protect the firmware volume (section 4).

## 3. Installation

`ItsShimInstall()` runs on the boot core from `ArmPlatformInitialize()` in
SEC, before any DXE driver and before the OS loader can start a hypervisor.
In order:

1. Return if the MMU is on (everything below writes DRAM directly). Nothing
   is written; `ItsShimPublishHob()`, which runs later in SEC but still
   before SEC turns the MMU on, finds the MMU on by itself and reports it.
2. `TakeOverShimMemory()`, on every boot whatever the setting: clean and
   invalidate the shim memory, copy a previous boot's state (warm reset,
   signature `RKITSHIM`) to the previous-boot area, clear the live area.
   Returns whether the previous boot ended in a shim panic. With the shim
   off, this memory is ordinary RAM that nothing uses yet in SEC.
3. Previous boot panicked: write the signature `RKITSKIP`, keep the memory
   reserved for this boot so that the record can be read, and return
   without installing (section 10.2). This does not depend on
   `ItsShimMode`: after a panic in a "next boot only" boot the variable is
   already back to disabled, and the record must be reported all the same.
4. Read `ItsShimMode`. Not enabled: return, nothing else changes (except
   the status record below).
5. Check: entered at EL2; the boot core has a valid index; the EL2 code
   lies inside the firmware volume (which the memory map reserves); DRAM
   banks known; both ITS report physical LPI support (`GITS_TYPER.Physical`).
   Record which `GITS_BASER<n>` are implemented (Type not 0),
   `GICR_TYPER.DirectLPI`, and the number of GIC-600 error records
   (`GICT_ERRIDR.NUM`, [GIC600] Table 4-55).
6. `HandOverGic()`: if an ITS is enabled or a Redistributor has
   `EnableLPIs` set, do not install (W5 would fail anyway). For an ITS that
   is disabled: clear a non-zero `GITS_CWRITER` (Windows never writes
   `GITS_CWRITER` before its first command, and writing `GITS_CBASER`
   clears `GITS_CREADR` but not `GITS_CWRITER`, [GIC] page 815, so a stale
   `GITS_CWRITER` would make the ITS execute whatever lies in the queue),
   and clear a `Valid` bit left in `GITS_CBASER` or `GITS_BASER<n>` (W5).
   Both are logged; neither happens after a cold or a warm reset on this
   board.
7. Build the stage 2 tables, fill the stacks with a pattern, and in
   diagnostics mode clear the GIC-600 error records and enable error
   reporting in `GITS_FCTLR` (keeping `SIP` at 0: writing 1 starts a cache
   scan, [GIC600] Table 4-38).
8. Write the state, clean it to DRAM, set up the core's EL2 registers
   (`ItsShimInitCpu()`), turn on the EL2 MMU, invalidate the EL1&0 TLB
   entries once every register of the regime has its final value (section
   5.3), and ERET to EL1 at the return address, on the same stack, with
   UEFI's `VBAR` and `SCTLR` I bit.

Any failure before step 8 leaves the system as without the shim (the
memory is cleared and is not reserved: `ItsShimMemoryInUse()` is false).
Every return from step 4 on leaves the reason at the start of the cleared
memory (`ITS_SHIM_OFF_RECORD`, signature `RKITSOFF`); `ItsShimPublishHob()`
copies it into the HOB and clears it in the same boot, before the memory
becomes free RAM, so that a later boot that does not get as far as writing
its own record can't report this one (section 11.1).

## 4. Memory

The shim uses 256 KB at `0x08000000`, the top of the DRAM below OP-TEE
(`0x08400000`). `Rk3588Mem.c` marks it reserved while the shim runs or
holds a panic record, and splits the "System RAM (< OP-TEE)" region around
it. The location is fixed so that it is the same on every boot (a
hibernation image must find the same memory map). The gap after the
firmware volume cannot be used: U-Boot SPL puts the FIT's device tree
right after the firmware image.

| Offset | Size | Contents |
|---|---|---|
| `0x00000` | 16 KB | State (10,816 bytes, version 6): counters, log (256 entries; the first 32 are kept, the rest is a ring), the first 32 rejected accesses (section 6.1), per ITS and per core data, panic record. |
| `0x04000` | 8 KB | Stage 2 level 1 (two concatenated tables). |
| `0x06000` | 4 KB | Stage 2 level 2 for `0xC0000000`-`0xFFFFFFFF`. |
| `0x07000` | 4 KB | Stage 2 level 3 for the 2 MB holding the GIC. |
| `0x08000` | 64 KB | EL2 stage 1 tables. |
| `0x18000` | 64 KB | EL2 stacks: per core 4 KB guard page (not mapped at EL2) and 4 KB stack. |
| `0x28000` | 4 KB | Stage 2 level 2 for `0x00000000`-`0x3FFFFFFF`. |
| `0x29000` | 4 KB | Stage 2 level 3 for the 2 MB holding the shim. |
| `0x2A000` | 8 KB | Per core 1 KB stack for exceptions taken at EL2 (panic path). |
| `0x2C000` | 16 KB | Stage 2 level 3 for the 2 MB blocks holding the firmware volume (3 of 4 used). |
| `0x30000` | 9,472 bytes | Copy of the previous boot's statistics, log and rejected access records. |

The EL2 code is not copied: it executes in place in the firmware volume
(`0x200000`-`0x6FFFFF`), which stays reserved for the life of the system.

Protection:

- Stage 2 maps the shim memory read-only and not executable for EL1/EL0
  (`S2AP = 01`, `XN = 10`). A write from the OS or from UEFI takes a stage 2
  permission fault, and the shim injects an external abort into EL1
  (section 10.1). Reads stay allowed so that tools can read the counters
  and the log.
- The firmware volume is mapped by 4 KB pages, read-write while UEFI runs
  from it at EL1. At ExitBootServices `RK3588Dxe` calls
  `ITS_SHIM_HVC_PROTECT_FIRMWARE` (section 9), and the shim makes the
  volume read-only and not executable for EL1/EL0, so that the OS can't
  change the EL2 code. Before that, UEFI drivers and the OS loader run at
  EL1 with the volume writable: they are as able to change the shim as
  they are able to change the rest of the firmware.
- The GIC is never given a table in TF-A, OP-TEE, the shim memory or the
  firmware volume (section 6.2): the GIC accesses its tables as a bus
  master, without stage 2, and writes most of them.
- The EL2 stage 1 map does not include TF-A's first 2 MB of DRAM nor OP-TEE
  (16 MB at `0x08400000`); cache maintenance never touches them either.
- Each EL2 stack sits above an unmapped guard page; an overflow faults
  (and the vector switches to the exception stack, section 10).

The shim is not an isolation or security boundary. It keeps the CPUs at
EL1 and EL0, and the GIC, from writing the shim; other bus masters that
no SMMU translation restricts (PCIe devices, DMA controllers) can still
write any memory, as they can without the shim. Without the shim the OS
runs at EL2 and can write any memory itself, so the shim does not leave
the system less isolated than it is without the shim.

DXE learns about the shim through a HOB (`gRK3588ItsShimHobGuid`,
`ITS_SHIM_HOB_DATA`: active or skipped, the panic record of the previous
boot, and the status of section 11.1), built in every boot by
`ItsShimPublishHob()` from `Rk3588Mem.c`. DXE does not need to read the
shim memory or guess from the memory map. SEC keeps no global variables
(its image executes in place), hence the record in the shim memory between
`ItsShimInstall()` and `ItsShimPublishHob()`.

## 5. Translation regimes

Both are identity maps with a 4 KB granule.

### 5.1 EL2 stage 1 (shim code and data)

| Register | Value | Fields |
|---|---|---|
| `MAIR_EL2` | `0x44FF0400` | Attr0 Device-nGnRnE, Attr1 Device-nGnRE, Attr2 Normal Inner/Outer Write-Back RW-allocate, Attr3 Normal Non-cacheable. |
| `TCR_EL2` | `0x80823519` | T0SZ 25 (39-bit VA, start at level 1), IRGN0/ORGN0 WB RW-allocate, SH0 Inner Shareable, TG0 4 KB, PS 40 bits, RES1 bits 31 and 23. |
| `SCTLR_EL2` | `0x30C5183D` | M, C, SA, I and the RES1 bits; A = 0, WXN = 0, EE = 0. |

DRAM (minus TF-A and OP-TEE) is Normal Write-Back, `0xF0000000`-`0xFFFFFFFF`
is Device-nGnRE and not executable, everything else is unmapped.

### 5.2 Stage 2 (EL1 and EL0)

| Register | Value | Fields |
|---|---|---|
| `VTCR_EL2` | `0x80023558` | T0SZ 24 (40-bit IPA), SL0 = 1 (start at level 1 with two concatenated tables, [ARM] D8.2, page 7884), IRGN0/ORGN0 WB RW-allocate, SH0 Inner Shareable, TG0 4 KB, PS 40 bits. |
| `VTTBR_EL2` | shim + `0x4000` | VMID 0. |
| `HCR_EL2` | `0x80080003` | VM (stage 2 on), SWIO ("can be implemented as RES1", [ARM] page 9152), TSC (trap SMC, section 8), RW (EL1 is AArch64). IMO/FMO/AMO clear: interrupts and SErrors go to EL1, as without the shim. Nothing else is trapped. |

`ACTLR_EL2` is left as TF-A hands it over: 0, its reset value (logged at
every installation). On both cores its bits only decide whether EL1
Non-secure may write the IMPLEMENTATION DEFINED control registers
(`CPUACTLR`, `CPUECTLR`, `CPUPWRCTLR`, the `CLUSTER*` registers, `ERXPFG*`;
on the Cortex-A76 also the activity monitors), and 0 means it may not
([A76TRM] 13.6, pages 106-109; [A55TRM] 3.2.6, pages 238-240). This is
what a hypervisor such as KVM leaves too: the OS reads these registers but
does not configure the cores, which TF-A has done. Any trap the shim does
not handle is answered as in section 10.1 and counted in `Injected`; it
was 0 in every board run under Linux and Windows.

The whole 40-bit IPA space is mapped to itself as Normal Write-Back
(`MemAttr = 0b1111`), Inner Shareable, read-write, with these exceptions:

- The first 4 KB of each ITS (`0xFE640000`, `0xFE660000`) and of each
  core's Redistributor `RD_base` (`0xFE680000 + n * 0x20000`): not mapped,
  so that EL1 accesses take a stage 2 translation fault. These 10 pages hold
  every register the shim emulates. The ITS translation page
  (`GITS_TRANSLATER`, where devices write their MSIs) and the
  Redistributor `SGI_base` pages are not trapped, so device MSIs, SGIs and
  PPIs never go through the shim.
- The shim memory: read-only (section 4).
- The firmware volume: 4 KB pages, read-only after ExitBootServices
  (section 4). Making it read-only changes only the access permissions of
  valid page descriptors, which needs no break-before-make ([ARM] D8.17.2,
  rule RWHZWS, page 8048: required for changes of memory type,
  shareability, cacheability, output address or block size); the block was
  split into pages when the tables were built, before stage 2 was on.

Why this leaves the OS's own mappings unchanged: with `HCR_EL2.FWB = 0`
(the Cortex-A55 and A76 do not implement FEAT_S2FWB) and stage 2
`MemAttr = 0b1111`, "the combined memory type and Cacheability attributes
are the output memory type and Cacheability attributes from stage 1"
([ARM] D8.6.5.2, page 7986). A Device mapping stays Device ([ARM] Table
D8-97, page 7985). Shareability combines to the more shareable of the two
for cacheable Normal memory ([ARM] Table D8-103, page 7989), so a stage 1
Non-shareable cacheable mapping becomes Inner Shareable: hardware coherency
among the cores is added, none is taken away.

The property table could have been made Non-cacheable in stage 2 instead
of being cleaned (Table D8-98: Non-cacheable in either stage wins). This
was not done: it would give one page two different memory types depending
on the stage 2 entry, which the OS can't see, and would need splitting the
DRAM block mappings wherever the OS puts the table. A uniform stage 2 keeps
the shim out of the OS's memory types entirely; the cost is the clean in
section 7.

### 5.3 Processor errata

The board's cores are Cortex-A55 r2p0 (`MIDR_EL1 0x412FD050`) and Cortex-A76
r4p0 (`0x414FD0B0`). Errata still open on these revisions that concern
what the shim does:

| Erratum | What it is | Why it does not apply, or what the shim does |
|---|---|---|
| A55 1530923 ([A55]) | A speculative `AT` can cache a translation of an out-of-context regime while its registers are being switched. | The workaround is needed only by software that switches the registers of the EL1&0 regime (a hypervisor changing VMs); the shim never does. Its own `AT S12E1R`/`S12E0R` (instruction decoding, section 6.1) run with the OS's registers in place. The one moment with the regime half set up is installation and core entry: there the shim invalidates the EL1&0 TLB entries (`TLBI ALLE1`) after `HCR_EL2` and `SCTLR_EL1` have their final values, right before the `ERET`. |
| A55 2441007, A76 4193800 (CVE-2025-10263) ([A55], [A76]) | A store on another core can complete through the old translation after a broadcast `TLBI` and `DSB`. | The only translation the shim changes after installation is the firmware volume's permissions (section 4), at ExitBootServices, when no other core runs (UEFI starts none; the OS starts them later through PSCI). The extra `TLBI VALE1IS, XZR` and `DSB ISH` that both notices give as the workaround are issued anyway. Linux 6.12 detects the same errata on this board ("Broken broadcast TLBI completion") and applies the same workaround in its own TLB maintenance. |
| A55 1131793 ([A55]) | Two non-allocating stores to one line inside an exclusive loop can prevent the store-exclusive from succeeding. | The shim's exclusive loops (`LDXR`/`STXR`, `LDAXR`/`STLXR`) contain no other store. |
| A76 1791580, 1946160 ([A76]) | Concern LSE atomic instructions. | The shim uses none (load/store exclusive only). |

A76 1165522 (speculative `AT`) affects r0p0-r2p0 only.

When `ArmMmuLib` runs at EL1 under stage 2 and disables the MMU in
`ArmReplaceLiveTranslationEntry()` to split a block mapping, speculative
fetches on Cortex-A55 can allocate stale PoC instructions into the L1
I-cache. EDK2 must therefore invalidate the I-cache (`ic iallu; dsb nsh;
isb`) immediately after re-enabling the MMU. In this repository, that
fix is provided as patch `0001`
(`doorbell/src/edk2-patches/0001-UefiCpuPkg-ArmMmuLib-Invalidate-I-cache-after-re-ena.patch`).

## 6. Register emulation

### 6.1 Trap handling

A stage 2 data abort from EL1/EL0 is emulated if, and only if, it is a
translation fault (not a fault on a stage 1 table walk) on one of the
trapped pages, from a little-endian guest; anything else gets an injected
abort (section 10.1). The faulting IPA is `HPFAR_EL2.FIPA` combined with
the page offset from `FAR_EL2` ([ARM] page 9423).

With `ESR_EL2.ISV = 1` the syndrome gives size, register, direction, sign
extension and width ([ARM] D24.2, ISS encoding for a Data Abort). With
ISV = 0 (pairs, writeback forms) the shim reads the instruction through
`AT S12E1R` and decodes it (`ItsShimDecode()`): `LDR`/`STR` in all
addressing forms, the byte, halfword and signed variants, `LDP`/`STP`/
`LDPSW`/`LDNP`/`STNP`. SIMD&FP, exclusives, acquire/release, atomics,
unprivileged and literal loads are refused (abort injected). In every
board run so far all trapped accesses had ISV = 1 (`Decoded` = 0 in the
statistics); the decoder is there because the architecture allows the OS
to use these forms. The instruction is read again after the trap, so it is
checked against the trap before it is emulated: a load or a store as
`ESR_EL2.WnR` says, to the page in `FAR_EL2` (with `FnV = 0`); otherwise an
abort is injected.

Registers and widths are those of [GIC600] Table 4-35 (ITS control
registers, page 141) and Table 4-21 (Redistributor `RD_base`, pages
126-127): each register with its width, and a 64-bit register also with
32-bit accesses to either half ([GIC] 12.1.3, page 189). The GIC-600
"only accepts single beat accesses of the sizes for each register that are
shown in the Programmers model"; it rejects every other access, including
any access to a reserved offset, to `GITS_BASER2`-`7` (not implemented),
and to the Direct LPI registers (`GICR_SETLPIR`, `CLRLPIR`, `INVLPIR`,
`INVALLR`, `SYNCR`: "present only when Direct LPI registers are
configured", Table 4-21 note s, which `GICR_TYPER.DirectLPI = 0` reports).
A rejected access gets an OKAY response, reading zero and ignoring the
write, or SLVERR when `GICT_ERR0CTLR.UE` is 1 ([GIC600] 2.1, page 24; 4.8.2,
page 157). The shim answers such an access the same way without passing it
to the GIC: zero and ignored, or an injected external abort when it reads
`UE` as 1. The GIC-600 would also have written an error record
(`SYN_ACE_BAD`); the shim does not. On RK3588 `UE` is 0: before this rule,
the shim forwarded Windows' boot-time reads of `GITS_BASER2`-`7`, and they
completed, leaving only `SYN_ACE_BAD` records.

Each such access is counted (`ReservedAccesses`), and the first 32 of a
boot are kept in the state with kind, index, offset, width, direction, the
value written and `ELR_EL2`, so that the count can be traced to its source
(also for the previous boot). Measured, 24 per boot in each case, all from
the OS and none from the firmware:

| OS | Accesses | Instruction |
|---|---|---|
| Linux 6.1 (Armbian vendor kernel, device tree) | 12 writes of 0 to `GITS_BASER2`-`7` of both ITS, then 12 64-bit reads of them | `its_init` + 0x198, `__raw_readq` (`/proc/kallsyms`) |
| Linux 6.12 (Debian, ACPI) | the same | `its_reset_one` + 0x48 (the writes), `its_read_baser` + 0x30 (the reads) |
| Windows 11 (26100) | 24 64-bit reads of `GITS_BASER2`-`7` of both ITS, in two passes | two code locations in `ntoskrnl.exe` (the program counters recorded by the shim, matched against the module list of the same boot; in this build `hal.dll` is a 24 KB image and the GIC code is in `ntoskrnl.exe`) |

Linux resets every `GITS_BASER<n>` before probing and then reads each one
to find its type; Windows reads each one twice. Both treat a register that
reads as zero as absent, which is what a rejected access returns.

A misaligned access is not emulated (abort injected). After an emulated
access the return address is advanced by the instruction size (`ESR.IL`)
and `SPSR_EL2.SS` is cleared: the trap was taken with `SS = 1`, as for every
synchronous exception whose preferred return address is the instruction
itself ([ARM] D2.11.5.1, Table D2-21 and its Note, page 7509), and a
debugger stepping the instruction at EL1 must stop at the next one. A
load-acquire syndrome (`ISS.AR`) adds a `DMB SY` after the read.

### 6.2 What is done with each register

| Register | Write | Read |
|---|---|---|
| `GITS_CBASER`, `GITS_BASER0`-`1` | Refused if it makes a table valid in firmware memory (below). Otherwise InnerCache, OuterCache and Shareability replaced by Inner Non-cacheable, Outer as Inner, Non-shareable (mask `0x38E0000000000C00`, value `0x0800000000000000`: what Linux programs for 3588001); the OS's value is kept as a shadow; then the maintenance in section 7. | Hardware value, with the attribute fields from the shadow, so that W2 passes. Fields the hardware decides (Type, Entry_Size, Page_Size, Indirect) come from the hardware. |
| `GITS_BASER2`-`7` | Ignored (not implemented, section 6.1). | Zero. |
| `GICR_PROPBASER`, `GICR_PENDBASER` | Same with mask `0x0700000000000F80`, value `0x80` (Inner Non-cacheable, Non-shareable); `PROPBASER` base and IDbits are recorded (all Redistributors share the table, [GIC] 5.1.1, page 85). With `EnableLPIs` already set, refused if the tables would be in firmware memory. | As above. |
| `GITS_CTLR` | `Enabled` 0 to 1: if the hardware `GITS_CWRITER` is not where the shim stopped parsing (the OS rewrote `GITS_CBASER`, which resets `GITS_CREADR` only, and did not write `GITS_CWRITER` since), the commands up to it are parsed and cleaned first, and logged. | Forwarded. |
| `GITS_CWRITER` | New commands parsed and cleaned, property table cleaned (section 7), then forwarded. An offset outside the queue is CONSTRAINED UNPREDICTABLE ([GIC] 12.19.5, page 819): the ITS processes no command until a valid offset is written, or uses an UNKNOWN valid offset (and may then run commands the shim has not cleaned). The shim forwards it but keeps its own position at the last valid offset. | Forwarded. |
| `GITS_CREADR` | | Forwarded; `Stalled` is logged once; the watchdog (section 10.3) runs, on 64-bit reads (Windows) and 32-bit reads of the low half (Linux, `readl_relaxed()`). |
| `GICR_CTLR` | `EnableLPIs` set: refused if the property or pending table is in firmware memory; otherwise both are cleaned before the write reaches the hardware. | Forwarded. |
| `GICR_INVLPIR`, `GICR_INVALLR` | Not present on this GIC (section 6.1). With `DirectLPI = 1` the property table would be cleaned first. | |
| Other registers of the two tables in 6.1 | Forwarded unchanged. | Forwarded unchanged. |

Firmware memory is TF-A (the first 2 MB), OP-TEE, the shim memory and the
firmware volume. The GIC accesses its tables as a bus master, without
stage 2, and writes most of them (ITTs, device and collection tables,
pending tables), so a table there would let the OS have the GIC overwrite
the secure world or the shim. A register write that would hand such a table
to the GIC is not forwarded: the OS gets an external abort, as for a write
the GIC rejects, and the shim counts (`Refused`) and logs it. The range
checked is the one the GIC will use: `GITS_CBASER` and `GITS_BASER<n>` are
checked with the page size the OS wrote, and `GITS_BASER<n>` again with the
page size the hardware took after the write ([GIC] allows Page_Size to be
fixed; this GIC-600 takes 4 KB from Windows and 64 KB from Linux), in which
case the register is made invalid again while the ITS is still disabled.
Memory the OS describes in memory rather than in a register can't be
refused that way: an ITT (`MAPD`) or a level 2 page of an indirect table
in firmware memory makes the shim panic (section 10.2) before the command
reaches the ITS.

The shadow and the hardware are updated under a lock per ITS (and one for
all Redistributors), so a 32-bit write of one half and a read from another
core see a consistent register. Implemented `GITS_BASER<n>` are known from
installation; reading one does not read the hardware's Type again.

## 7. Cache maintenance

Who writes each kind of memory decides whether a clean is enough or a
clean and invalidate is needed: if the GIC writes it, a line still in a
CPU cache, even a clean one, would hide what the GIC wrote from a later
read, and a dirty one would overwrite it when evicted. All maintenance is
by physical address to the point of coherency, only for DRAM the shim maps
(section 4), and ends with `DSB SY` before the register write that makes
the GIC use the memory.

| Memory | Written at run time by | Shim action | When | Linux equivalent |
|---|---|---|---|---|
| Command queue | CPU | clean (`DC CVAC`) each new command | `GITS_CWRITER` write, before forwarding; `GITS_CTLR.Enabled` 0 to 1 if commands are pending that the shim has not seen | `its_flush_cmd()` |
| | | clean and invalidate the whole queue | `GITS_CBASER` write | |
| LPI property table | CPU | clean the whole table | every `GITS_CWRITER` write; `EnableLPIs`; `INVLPIR`/`INVALLR` (where present) | `lpi_write_config()` |
| | | clean and invalidate | `GICR_PROPBASER` write | `its_setup_lpi_prop_table()` |
| Device and collection tables | ITS | clean and invalidate the table, and every second-level page of an indirect table | `GITS_BASER<n>` write with Valid | `its_setup_baser()`, `its_alloc_table_entry()` |
| | | clean the level 1 entry, clean and invalidate its second-level page | `MAPD`, `MAPC` with an indirect table | |
| ITT | ITS | clean and invalidate `2^EventIDbits * ITT entry size` bytes | `MAPD` with V = 1 | `its_create_device()` |
| Pending tables | Redistributor | clean and invalidate | `GICR_PENDBASER` write; `EnableLPIs` | `its_allocate_pending_table()` |

The property table is cleaned on every `GITS_CWRITER` write because
Windows changes LPI configuration bytes and then issues `INV` (or another
command) without maintenance; the command reaches the ITS only through
`GITS_CWRITER`, so the table is in DRAM before the Redistributor is told
to read it. Under Windows (IDbits 14) each `GITS_CWRITER` write cleans
24 KB, and the longest trap of each boot measured took 21.6 to 26.2 us.
Under Linux (IDbits 15) it cleans 56 KB, and the longest trap took 212.3
to 218.2 us.

`DC IVAC` executed at EL1 with `HCR_EL2.VM = 1` performs a clean and
invalidate ([ARM] D7.5, page 7842), so an OS invalidate can't discard data
the GIC needs either.

## 8. PSCI and secondary cores

TF-A enters a core started by `CPU_ON`, or woken from a powerdown
`CPU_SUSPEND`, at the highest Non-secure Exception level, EL2 here ([PSCI]
6.4.1, page 83), at the entry point given in the call. An OS entry point
would run the OS at EL2 without the shim. So the shim traps SMC
(`HCR_EL2.TSC = 1`; a trapped SMC is taken to EL2 regardless of
`SCR_EL3.SMD`, [ARM] page 2714) and:

| Call | Shim action |
|---|---|
| `CPU_ON` (32/64) | Check the entry point; take the target core's slot; ask TF-A whether the core is off (`AFFINITY_INFO`, below) and answer without forwarding if it is not; store the entry point, the context ID and the caller's endianness (`SCTLR_EL1.EE`) in the slot; `DSB ISH`; call TF-A with the shim's entry point instead. The target core sets up EL2 (`ItsShimInitCpu()`), releases the slot, and ERETs to the OS entry point at EL1h with D, A, I, F masked, MMU and caches off, the caller's endianness, `X0` = context ID ([PSCI] 6.4.3, pages 84-85). |
| `CPU_SUSPEND`, `CPU_DEFAULT_SUSPEND`, `SYSTEM_SUSPEND` (32/64) | Same with the calling core's resume slot, without the check (below). A standby state returns from the SMC without using it. |
| Owning entity 6 (vendor hypervisor), fast calls | Handled by the shim, as the same calls through `HVC` (section 9). |
| SDEI (`0xC4000020`-`0xC400003F`), `FFA_SECONDARY_EP_REGISTER` (`0xC4000087`) | `NOT_SUPPORTED`: they register entry points of their own, which TF-A would enter at EL2, outside the shim. Function IDs as TF-A defines them ([TFA]). Neither service is built into the TF-A of RK3588 (`SDEI_SUPPORT = 0`, no SPMD), so this changes nothing today. |
| everything else | Forwarded to EL3 unchanged, registers as the OS left them. |

The `CPU_ON` entry point must be 4-byte aligned and in DRAM the OS may use
(not TF-A, OP-TEE, the shim memory or the firmware volume); otherwise the
call returns `INVALID_ADDRESS`, which PSCI defines for an entry point "known
by the implementation to be invalid" ([PSCI] 5.6.2, page 57). TF-A can't
check the OS's entry point, as it only sees the shim's, and the TF-A of
RK3588 checks none anyway (no `validate_ns_entrypoint` in `plat/rockchip`,
[TFA]).
A suspend call's entry point is not checked: a standby state ignores it,
and Linux passes 0 there. A core that wakes from a powerdown state whose
call had no entry point makes the shim panic (reason 13).

Only a core that is off is given to TF-A. TF-A v2.15 stores the entry
point of a `CPU_ON` in the target core's warm boot entry point
(`psci_cpu_on()`, `lib/psci/psci_main.c`) before it checks that the core
is off (`psci_cpu_on_start()`, `psci_on.c`), and a core that wakes from a
powerdown `CPU_SUSPEND` enters through that same entry point
(`psci_warmboot_entrypoint()`, `psci_common.c`) ([TFA]). A `CPU_ON` of an
online core is answered `ALREADY_ON`, as PSCI requires ([PSCI] 5.6.2, page
57), but if that core is idle in a powerdown state it now wakes at the
`CPU_ON` entry point instead of its own. Through the shim it woke at the
shim's `CPU_ON` entry with no `CPU_ON` in progress and entered the OS at
the stale entry point of the earlier call: without the check and panic
below, the board hangs when a test sends `CPU_ON` with a valid entry
point to an online core (section 13.2). Without the shim the core would enter the OS at the
caller's entry point, equally wrong. So the shim, holding the target's
slot, first asks TF-A for the core's state with `AFFINITY_INFO` (lowest
affinity level 0, [PSCI] 5.1.5, page 34) and forwards the `CPU_ON` only if
the answer is OFF. While the shim holds the slot the core can't go from
off to on: only `CPU_ON` turns a core on, and every `CPU_ON` from EL1
comes through the shim. A core that arrives at the shim's `CPU_ON` entry
point while its slot is free makes the shim panic (reason 14) instead of
entering the OS.

TF-A had this ordering from v2.13.0 ("feat(psci): remove cpu context
init by index") until the fix "fix(psci): serialize cpu_on entry
publication", which stores the entry point only once the core is found
off; v2.16.0 and lts-v2.14.15 contain the fix, while v2.13.0 to v2.15.0
and the post-v2.15.0 snapshot built by edk2-rk3588 do not ([TFA],
[TFA216]). On the board, a test build without the `AFFINITY_INFO` check
got `ALREADY_ON` from TF-A under both, but under the v2.15.0 snapshot
the core then woke at the shim's `CPU_ON` entry (panic 14), while under
v2.16.0 it kept resuming at its own entry point (section 13.2). The check
stays: it costs one SMC per `CPU_ON`, and it keeps the shim correct with
the affected versions and with BL31 binaries whose ordering can't be
read (rkbin).

Return codes: a second `CPU_ON` of a core whose slot is still in use gets
`ON_PENDING` ([PSCI] page 57); an MPIDR the shim does not know gets
`INVALID_PARAMETERS` rather than being forwarded (TF-A would enter that
core outside the shim); a core that `AFFINITY_INFO` reports ON or
ON_PENDING gets `ALREADY_ON` or `ON_PENDING`, an `INVALID_PARAMETERS`
from it is returned as is, and anything else as `INTERNAL_FAILURE` (the
codes `CPU_ON` may return, [PSCI] page 33); TF-A's own errors from the
forwarded call are returned and release the slot. The SMC32 calls use only
the lower 32 bits of their arguments.

A core entering through the shim's entry point sets `VBAR_EL2` and its
exception stack (`TPIDR_EL2`) before anything else, so that even a fault
before its C code runs ends in a recorded panic; then it turns on the EL2
MMU, sets up the rest, and invalidates the EL1&0 TLB entries right before
the `ERET` (section 5.3).

A trapped SMC is a trap exception, not a Secure Monitor Call ([ARM] D2.11,
page 7509), so its preferred return address is the SMC itself ([ARM] D1.4,
page 7382); the shim steps over it, clearing `SPSR_EL2.SS` (section 6.1). `CPU_SUSPEND` from the idle loop is the
most frequent trap (one Linux session: 52,734 SMC traps against 730 ITS
commands); it is not timed and does not update the published statistics.

## 9. Hypervisor calls

SMCCC vendor specific hypervisor service, owning entity 6 ([SMCCC] 6.1,
page 27), fast calls, through `HVC` or `SMC` (the FADT tells the OS to use
SMC; the shim takes those calls instead of forwarding them):

| Function ID | Returns |
|---|---|
| `0x8600FF00` Call Count | 3 (the calls other than the general queries) |
| `0x8600FF01` Call UID | `0xDF650F8A 0x2F48677F 0xADD42592 0xEB37B901` |
| `0x8600FF03` Revision | 6, 0 (the state layout version) |
| `0xC6000000` State (SMC64) | `X0` signature, `X1` state address, `X2` version, `X3` size |
| `0x86000001` Protect firmware | 0. Makes the firmware volume read-only and not executable for EL1/EL0 (section 4); a second call has no further effect. `RK3588Dxe` calls it at ExitBootServices through `SMC`, which without the shim reaches TF-A and gets `NOT_SUPPORTED`. |
| `0x86000F00` Test panic | Diagnostics mode only: panic on purpose (section 10.2); otherwise `NOT_SUPPORTED` |
| anything else | `NOT_SUPPORTED` (-1, [SMCCC] 5.2, page 24) |

The general queries follow [SMCCC] 6.2 (page 28). Call Count is deprecated
from SMCCC v1.2 on and is optional; it is kept because it costs nothing.

## 10. Failures

### 10.1 What the OS gets

An access the shim does not emulate (misaligned, a decoded instruction
that does not match the trap, a big-endian guest), a write to the shim
memory or, after ExitBootServices, to the firmware volume, a register
write that would give the GIC a table in firmware memory, an access the
GIC-600 rejects while `GICT_ERR0CTLR.UE` is 1 (section 6.1), or any other
unexpected trap from EL1/EL0 is turned into the exception the OS would get
for memory that isn't there: a synchronous external abort (data or
instruction abort, `DFSC = 0x10`) or an Unknown reason exception,
delivered to the OS's `VBAR_EL1` vector for its current mode with
`ESR_EL1`, `FAR_EL1`, `ELR_EL1`, `SPSR_EL1` set and `PSTATE.PAN`/`SSBS`
handled as the architecture does on exception entry. Each one is counted
and logged.

### 10.2 Panic, reset, skip

The shim itself must never fault. A panic is also how it stops what it
can't refuse otherwise. The reasons (`ITS_SHIM_PANIC_*`):

| Reason | |
|---|---|
| 1-4 | Exception at EL2 (synchronous, IRQ, FIQ, SError) |
| 5-8 | SError, asynchronous exception from AArch32, IRQ or FIQ from EL1/EL0 taken to EL2 (none should be: `HCR_EL2.IMO/FMO/AMO` are 0) |
| 9 | Test call (section 9, diagnostics mode) |
| 10 | A core entered through the shim with an index that does not match its MPIDR |
| 11 | An ITS has not moved for `ITS_SHIM_STUCK_PANIC_SECONDS` (10 s; 2 s in diagnostics mode) with commands pending (section 10.3) |
| 12 | An ITT or a level 2 page of an indirect ITS table in firmware memory (section 6.2) |
| 13 | A core woke from a powerdown suspend whose call had no entry point (section 8) |
| 14 | A core entered through the shim's `CPU_ON` entry point while no `CPU_ON` of it was in progress (section 8) |

Then:

1. The first core to panic records reason, `ESR`, `ELR`, `FAR` and MPIDR
   (compare-and-swap; later cores just wait), cleans the state to DRAM, and
   calls PSCI `SYSTEM_RESET`.
2. The next boot finds the record in DRAM (warm reset), copies it to the
   previous-boot area, and does not install the shim for this boot
   (signature `RKITSKIP`), whatever `ItsShimMode` says. A shim that panics
   every time can't keep the board in a reset loop.
3. `RK3588Dxe` reports the panic on the debug console and in the volatile
   variable `ItsShimLastPanic` (reason, ESR, ELR, FAR, MPIDR). The boot
   after that installs the shim again.

Exceptions at EL2 switch to the core's own exception stack first, so a
stack overflow into the guard page can still be reported.

What this relies on, and what is left when it does not hold:

- The record must survive the reset in DRAM: TF-A's `SYSTEM_RESET`, then
  the DDR initialisation of the next boot's TPL. This holds on the ROCK 5T
  with rkbin v1.56's TPL and both BL31s used here (every panic test of
  section 13.2), but another TPL or DDR set-up could clear it, and a shim
  that panics on every boot would then reset the board in a loop.
- A hang at EL2 without a panic (an endless loop, which no test has shown)
  or a hang of the OS that does not involve the ITS is not caught. Ways
  back: the setup menu, when it is reachable; "next boot only", which a
  boot that never reaches early DXE does not reset, so this only helps for
  hangs after that; and, with no setup menu, the recovery key: held at
  power-on it resets the SoC into MaskROM (`Rk3588.c`), from which the SPI
  flash can be rewritten over USB.

### 10.3 Watchdog and diagnostics

Every `GITS_CREADR` read by the OS (64-bit, or 32-bit of the low half)
updates a per ITS watchdog. If commands are pending and `GITS_CREADR` has
not moved for 2 seconds, the command it sits on is logged once. If it still
has not moved after 10 seconds while the ITS is enabled, the shim panics:
Windows polls without a timeout (W4), so without this a stalled ITS is a
silent hang; with it, the board resets and the next boot runs without the
shim and reports why. Linux gives up on a command after 1 second and goes
on; under Linux a stalled ITS leads to the same panic once its later
commands have kept the ITS waiting 10 seconds in all. An ITS processes a
command in microseconds, so 10 seconds can't be an ITS that is merely
slow.

Diagnostics mode (`ItsShimMode` bit 3) adds: logging of GIC-600 RAS error
records as they become valid, a translation self-test of the first
mapping the OS creates on each ITS (`GITS_OPR` Trial and Track, [GIC600]
3.10.1, page 65), and on the 2-second watchdog hit the GIC-600 error
records, the command read again after invalidating its cache line
(`DC IVAC` at EL2: DRAM's copy, or the CPU's if the core cleans a dirty
line first, as `DC IVAC` from EL1 under stage 2 does, [ARM] D7.5) and a
panic, so that the board resets with the log kept instead of hanging.

The state (`ITS_SHIM_STATE` in `ItsShimInternal.h`) is at the start of
the shim memory, and the previous boot's copy at offset `0x30000`
(section 4). The memory is reserved, so an OS can map it uncached and
read it, for example Linux through `/dev/mem`. The reader used for the
board tests is not part of this EDK2 patch; in the companion repository
it is `test/armbian/shimstat.py`, and its offsets are checked against
the compiled layout by `test/host/state-offsets.sh` (section 13.1).

## 11. Configuration

UEFI variable `ItsShimMode` (UINT8, `gRK3588DxeFormSetGuid`), also in the
setup menu:

| Bits | Meaning |
|---|---|
| 1:0 | 0 disabled (default), 1 enabled, 2 next boot only (`RK3588Dxe` sets it back to 0 early in DXE, before the setup menu and the OS) |
| 3 | diagnostics (section 10.3); the setup menu offers 1 and 2 with it (`0x09`, `0x0A`) as separate choices |

Any other value is treated as disabled by SEC and replaced by the default
in DXE. Switching takes a full restart. The setup help text states the
consequences: no hypervisor (Hyper-V, VBS/HVCI, WSL2) while enabled; a
hibernation image made in one mode can't be resumed in the other; with
"Single Device" ECAM the OS can't reach buses behind a switch; a panic
makes the next boot run without the shim.

### 11.1 Status

`RK3588Dxe` publishes, in every boot, the volatile variable `ItsShimStatus`
(`gRK3588DxeFormSetGuid`, boot services and runtime access, 24 bytes,
`ITS_SHIM_STATUS_DATA`): version (`ITS_SHIM_VERSION`), status, the
`ItsShimMode` value SEC read (`0xFFFFFFFF` if it did not read it) and a
detail word. It answers "is the shim running, and if not, why" from the OS
without a debug build or a serial console.

| Status | Meaning | Detail |
|---|---|---|
| 0 | `ItsShimInstall()` did not run in this boot | |
| 1 | Active | |
| 2 | Disabled: `ItsShimMode` is 0 or absent | |
| 3 | Skipped: the previous boot ended in a shim panic (`ItsShimLastPanic`) | |
| 4 | `ItsShimMode` holds an undefined value (DXE then resets it to the default) | |
| 5 | SEC was entered with the MMU on | |
| 6 | SEC was not entered at EL2 | `CurrentEL` |
| 7 | The boot core's `MPIDR_EL1` is not one of the cores | `MPIDR_EL1` |
| 8 | The shim code is outside the firmware volume | its address |
| 9 | The `DDR_MEM` ATAG is missing or not usable | |
| 10 | The GIC is not the expected GIC-600 configuration | |
| 11 | The EL2 translation tables did not fit | |
| 12 | An ITS or the LPIs were already enabled (W5) | |

Statuses 1-4 were produced on the board (section 13.2); 5-12 are paths
that the firmware as built does not take.

## 12. ACPI

Only when the HOB says the shim is active, the system is at EL1, and the
state signature is present:

- IORT (table and node revision 0): two ITS group nodes (ID 0 = ITS0,
  ID 1 = ITS1) and one Root Complex node per PCIe segment. Segments 0-1 map
  to ITS1, 2-4 to ITS0. Requester IDs map to themselves as DeviceIDs; the
  DeviceID the ITS sees is the raw requester ID, without the segment
  (measured, and the reason the bus ranges of the segments on one ITS must
  not overlap). The largest DeviceID each ITS can receive is checked
  against `GITS_TYPER.Devbits`. Field by field against [IORT]: an ID
  mapping's Number of IDs is "the number of IDs in the range minus one"
  (Table 4, page 12), flags 0 (not a single mapping, Table 5, page 13); the Root Complex
  node's Cache Coherent Attribute "must match the value returned by the
  `_CCA` object" (Table 6, page 13), which the DSDT sets to 0 for all five host
  bridges, and the memory access flags are 0 accordingly (note under
  Table 7, page 14: "If CPM is 0x0 then CCA must be 0x0"); ATS not supported; the PCI segment number is the one in
  the MCFG and `_SEG` (Table 17, page 24).
- Why revision 0: its layout (the ID mappings at offset 32 of a Root
  Complex node, `STATIC_ASSERT` in the driver) carries everything the
  mapping needs. The later revisions (issue D on, [IORT] Table 1-1, page 2)
  add node identifiers, the root complex memory address size limit and
  PRI/PASID flags, none of which applies here. Both OSes parse it:
  Windows 11 (26100) and Linux 6.12 (section 13.2, booted with ACPI: Linux
  creates the MSI domains on both ITS and maps the NVMe and both Ethernet
  controllers through it). A later revision has not been tried.
- MADT: one GIC ITS structure per ITS, with the IDs above: type `0xF`,
  length 20, the GIC ITS ID unique to each ITS, the physical base address,
  reserved fields zero ([ACPI] 5.2.12.18, Table 5.42).
- FADT: "MSI Not Supported" cleared: `IAPC_BOOT_ARCH` bit 3, "If set,
  indicates to OSPM that it must not enable Message Signaled Interrupts
  (MSI) on this platform" ([ACPI] 5.2.9.3, Table 5.11).
- MCFG device-1 mapping: with "Single Device" ECAM, a segment whose root
  port answers configuration requests for every device number gets
  `BaseAddress + 0x8000` so that the OS sees one device. Its configuration
  writes then go out as device 1, the device captures that as its
  requester ID, and its MSIs carry DeviceID `(bus << 8) | 0x08`. For such a
  segment the IORT Root Complex node maps `bus << 8` (8 IDs, functions
  0-7) to `(bus << 8) | 8`. Both changes are made together at
  ExitBootServices under the same condition. Before this was found,
  Windows stopped with 0x7B: the NVMe MSIs reached ITS1 with an unmapped
  DeviceID (RAS record 14, `INT_UNMAPPED_DEVICE`).

If any table can't be added (an IORT already present, no memory), the shim
stays installed but the OS is not told about the ITS, and uses INTx as
without the shim.

A separate fix in the same driver, not tied to the shim: for those
segments, iATU outbound region 1 (configuration type 1) is disabled at
ExitBootServices. In the OS's numbering of the offset bus, device d is at
`base + 0x8000 + d * 32 KB`: its device 0 is device 1 of bus 1 in the
configuration type 0 window (64 KB: devices 0 and 1), its devices 1-30 are
devices 2-31 of bus 1, which no window covers, and its device 31 is the
first device of bus 2, in the type 1 window. In "Single Device" mode the
OS never needs a second bus; with the window left on, that device 31 goes
out as a type 1 request, which an endpoint must treat as Unsupported
Request but the RTL8125 answers with its own registers, and a bus rescan
(or a resume from hibernation) shows a phantom device. The iATU register
definitions are shared with the host bridge library (`Rk3588Pcie.h`).

## 13. Evidence

### 13.1 Host tests

| Test | Result |
|---|---|
| Decoder against `objdump` (GNU binutils 2.42) as the oracle, every load/store encoding class | 253,244 encodings, 0 mismatches; 146 not compared because objdump aborts on them (all SIMD&FP, which the decoder refuses) |
| Decoder mutation test | 5 deliberate mutations, all caught |
| Stack use, compiler (`-fstack-usage`, call graph) and the final binary's prologues | worst path 1040 bytes (compiler) / 1104 bytes (binary), exception frame included, of the 4 KB stack; panic path 464 bytes of the 1 KB exception stack |
| State layout offsets as compiled, against the reader (`test/host/state-offsets.sh` and `test/armbian/shimstat.py` in the companion repository) | match |
| EL2 code (every function reachable from the vectors and entry points, following direct branches in the final binary) | 35 functions, all from this library; no FP/SIMD instruction, no indirect branch |

### 13.2 Board tests (ROCK 5T, 16 GB, open TF-A v2.15.0 snapshot and v2.16.0, rkbin v1.56 BL31)

| Test | Result |
|---|---|
| Shim off, Linux and Windows | no change from the unmodified firmware |
| Linux (Armbian, kernel with 3588001) with the shim, `ItsShimMode` 1 and 9 | 8 cores at EL1; NVMe on 9 ITS MSIs; deepest EL2 stack use 896-912 bytes (after the vendor call, PSCI and hotplug checks); guard pages intact; exception stacks unused |
| Hypervisor calls | as section 9 |
| EL1/EL0 write to the shim memory | stage 2 permission fault, abort injected (SIGBUS), memory unchanged |
| CPU hotplug, 7 cores off and on, 30 rounds | 210 cycles, no slot left pending |
| PSCI failure paths | `CPU_ON` of an unknown MPIDR: `INVALID_PARAMETERS` from the shim; entry point 0, unaligned, in the shim memory, in the firmware volume or in TF-A: `INVALID_ADDRESS` from the shim (also for an online core: the entry point is checked first) |
| `CPU_ON` of an online core with a valid entry point (section 8) | with the core held in its powerdown idle state (WFI idle state disabled), 5 calls: `ALREADY_ON` from the shim each time, no reset; a test build without the `AFFINITY_INFO` check: `ALREADY_ON` from TF-A, then the core woke at the shim's `CPU_ON` entry and the shim panicked (reason 14, MPIDR of that core); a test build with neither the check nor the panic hung the board; under rkbin v1.56 BL31 (closed source) the same build starts all 7 secondaries through the check, passes the 30 hotplug rounds and answers the online core with `ALREADY_ON` as well, and Windows comes up with 8 processors; under TF-A v2.16.0 the test build without the check got `ALREADY_ON` from TF-A 5 times and the core kept resuming normally (6437 powerdown wakes in the next 66 s), no panic |
| TF-A v2.16.0, same firmware volume (only BL31 changed) | 8 cores, `ItsShimStatus` 1; PSCI failure paths, online-core `CPU_ON`, 30 hotplug rounds and firmware volume protection as above; watchdog panic 11 and skip; MSI stress: 4800 affinity changes, 8398 ITS commands, no stall; Windows with the shim: 8 processors, NVMe on 9 MSIs, no WHEA errors, 256 MiB copied both ways (hash equal); Windows without the shim: NVMe on INTx |
| Watchdog, `ItsShimMode` = 1 | ITS0 stalled on purpose (one undefined command put into the OS's queue by a test module), then Linux issues commands: panic 11 about 10 s after the stall, reset, the next boot skipped the shim and reported it |
| Linux 6.12 (Debian, booted with ACPI, no 3588001 handling) with the shim | all cores at EL1 ("HYP mode not available"); IORT, MADT ITS structures and FADT flag as section 12, checksums valid; ITS tables allocated Inner Shareable by Linux (rewritten by the shim); NVMe on 9 MSI-X (2 GiB direct read, 871 MB/s), both RTL8125 on 1 MSI each (256 MiB copied both ways over SSH, hash equal); 70 hotplug cycles; no panic, stall, refusal or injected abort |
| Windows with `MSISupported` = 1 on both RTL8125 and the RTL8852BE | 32 + 32 + 1 MSIs allocated next to the NVMe's 9; 256 MiB copied both ways over SSH, hash equal; settings restored afterwards. Only the NVMe and both RTL8125 actually use MSI/MSI-X through the ITS: `rtw89win` 0.0.12.22 skips the message-signaled interrupt resource on the RTL8852BE, which stays on INTx. |
| `ItsShimStatus` | 1 (active, mode `0x09`) under Linux and Windows; 4 with `ItsShimMode` = `0x04` (and DXE reset the variable to 0); 2 at the next boot; 3 after a test panic (mode not read) |
| Firmware volume protection | after ExitBootServices all 1280 page descriptors of the volume read-only; EL1 writes to it and to the shim memory get SIGBUS, contents unchanged |
| MSI stress: interrupt affinity churn (MOVI), NVMe direct reads, network flood | 4800 affinity changes, 8396 ITS commands, 4 x 3.9 GB reads, 20000 packets: no loss, no new GIC error, no stall, no injected abort |
| Panic path (test call) | reset, next boot skipped with `RKITSKIP`, `ItsShimLastPanic` reported, the boot after installs again; also when the panicking boot was "next boot only" (the variable already back to 0) |
| Windows 11 (26100) with the shim | NVMe on 9 MSIs, no WHEA errors, 18,716 random-read IOPS; tables as section 12; no phantom device on rescan |
| "Install refused" path (test build: GIC treated as in use) | shim not installed, memory not reserved, Linux at EL2 with KVM |
| Windows boot time | about 60 s to the network with and without the shim; some boots take about 220 s with and without the shim alike (the Bluetooth adapter of the Wi-Fi card starts 155 s late), so not related to the shim |

GIC-600 RAS record 0 shows `SYN_ACE_BAD` entries at boot under both OSes:
64-bit reads of `GITS_BASER2`-`7` and a 32-bit read of `GICD_TYPER2`,
registers GIC-600 does not implement; the TRM notes that accesses to
reserved offsets might be reported there as `SYN_ACE_BAD` ([GIC600], note
under Table 4-2). They come from the OS's probing. The shim answers the
`GITS_BASER2`-`7` accesses itself (section 6.1), so with the shim those
entries no longer appear; the Distributor is not trapped, and the
`GICD_TYPER2` read still leaves one.

### 13.3 Ablation

A test build (not part of this patch) reads a variable `ItsShimAblate`
whose bits switch off one part of the shim each, for one Windows boot each:

| Switched off | Result |
|---|---|
| nothing | up, NVMe on 9 MSIs |
| ITS attribute rewrite | up |
| Redistributor attribute rewrite | up |
| command queue maintenance | first command stalls the ITS, Windows hangs (section 1.3); the Retry experiment there shows the cause |
| all maintenance and attribute rewrites | same as command queue |
| property table maintenance | the NVMe's first MSI is never translated; Windows restarts |
| ITT maintenance | up |
| device/collection table maintenance | up |
| pending table maintenance | up |
| SMC trap (PSCI not followed) | secondary cores enter at EL2 outside the shim and fail; Windows reaches the desktop after 8 minutes on one core |

What this does and does not show: the command queue, the property table
and PSCI are needed for Windows to boot. The attribute rewrites and the
maintenance of the memory only the GIC writes (ITT, tables, pending tables)
did not cause a failure in one boot. They are kept because the TRM
requires Non-shareable accesses and Linux does the same maintenance for
the same erratum (section 1.1): the hazard they cover is a dirty line from
the OS zeroing the memory being written back over data the GIC wrote
later, which depends on cache eviction timing rather than on a single
boot.

## 14. Limitations

- ROCK 5T only. Addresses, core count and the IORT mapping are RK3588
  facts, but other boards have not been tested, nor the RK3582 and
  RK3583, whose disabled cores and PCIe controllers the shim has not met.
- Linux was tested in two ways: with its device tree (Armbian's vendor
  kernel, which does its own 3588001 maintenance, so the shim's work was
  redundant there and the run shows the shim does not break it), and with
  ACPI (Debian 6.12, which relies on the shim as Windows does). The ACPI
  run was one boot with a basic load (section 13.2), not the stress tests
  run under the device tree.
- The shim is not an isolation boundary (section 4): bus masters other
  than the GIC can write its memory, and before ExitBootServices so can
  firmware code at EL1.
- The panic skip relies on DRAM keeping the record across the reset
  (section 10.2).
- No hypervisor can run while the shim is active, and Windows can't resume
  a hibernation image made in the other mode.
- `SYSTEM_SUSPEND` is followed like `CPU_SUSPEND`. On the baseline open
  TF-A without optional patch `0011` (`--rk3588-suspend-wakeup`), deep
  suspend with wake-up could not be tested: an RTC alarm does not wake
  this board from it with or without the shim. Optional patch `0011`
  has been verified with RTC and power-key wake-up under the MCU
  doorbell setup, while its combination with the EL2 ITS shim has not
  yet been tested on the board. `CPU_SUSPEND` uses the same resume slot
  and entry code; one Linux session counted 19,828 core entries
  through the shim's entry points.
- The shim does not emulate GICv4 (no virtual LPIs). With
  `DirectLPI = 1` (not on RK3588) the Direct LPI registers would be
  forwarded, with the property table cleaned before an invalidation.
- Big-endian EL1/EL0 accesses to the GIC are not emulated (abort); PSCI
  entries do honour the caller's endianness.
- SDEI and the FF-A secondary entry point are refused (section 8).
- If the system hangs between installation and early DXE (before
  "next boot only" is reset), every reboot installs the shim again; the
  way back is the setup menu (if reachable), the panic skip, or the
  recovery key and MaskROM (section 10.2).

## References

- [GIC] Arm IHI 0069G, GIC Architecture Specification, GICv3 and GICv4.
- [GIC600] Arm 100336, GIC-600 Technical Reference Manual, r1p6.
- [ARM] Arm DDI 0487 N.a, Arm Architecture Reference Manual for A-profile.
- [PSCI] Arm DEN 0022F.b, Power State Coordination Interface 1.3.
- [SMCCC] Arm DEN 0028 1.5 F, SMC Calling Convention.
- [A76] Arm SDEN-885749 v34.0, Cortex-A76 Software Developer Errata Notice.
- [A55] Arm SDEN-859338 v16.0, Cortex-A55 Software Developer Errata Notice.
- [A76TRM] Arm 100798 0401-01, Cortex-A76 Core Technical Reference Manual, r4p1.
- [A55TRM] Arm 100442 0200-03, Cortex-A55 Core Technical Reference Manual, r2p0.
- [IORT] Arm DEN 0049E.f, IO Remapping Table, Platform Design Document.
- [ACPI] UEFI Forum, Advanced Configuration and Power Interface Specification 6.5
  (HTML edition: sections and tables are cited, not pages).
- [RKTRM] Rockchip RK3588 Technical Reference Manual, Part 1.
- [LINUX] Linux 7.4-rc1, `drivers/irqchip/irq-gic-v3-its.c`.
- [TFA] Trusted Firmware-A post-v2.15.0 snapshot (version 2.15.0 in its
  Makefile; the snapshot edk2-rk3588 builds):
  `include/services/sdei.h`, `include/services/ffa_svc.h`,
  `lib/psci/psci_main.c`, `lib/psci/psci_on.c`, `lib/psci/psci_common.c`,
  `plat/rockchip`.
- [TFA216] Trusted Firmware-A v2.16.0: `lib/psci/psci_on.c` ("fix(psci):
  serialize cpu_on entry publication").
