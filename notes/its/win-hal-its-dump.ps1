<#
.SYNOPSIS
  用 cdb 离线反汇编 ARM64 Windows 内核（如 ntkrnlmp.exe）中 HAL 的 GIC ITS / LPI 初始化代码。

.DESCRIPTION
  只读本地文件（内核镜像 + 符号缓存），默认不联网（符号路径仅指向本地缓存目录）。
  输出到 -OutDir（默认为本脚本所在目录 notes\its\）：
    win-hal-its-types.asm.txt      相关类型（dt）、HalpIts*/HalpGic3* 符号、HalpItsReadableRanges 内容
    win-hal-its-literals.asm.txt   各函数字面量池（BASER/CBASER/PROPBASER/PENDBASER 模板、bugcheck 标签、状态码）
    win-hal-its-init.asm.txt       HalpItsDiscover/ValidateIts/Initialize/ConfigureSettings/GetTablePageSize/
                                   AllocateDeviceTable/AllocateCollectionTable/UpdateTranslationTableRegister/
                                   Deinitialize/CaptureGlobalCrashdumpState
    win-hal-its-command.asm.txt    HalpItsExecuteCommand 与各类表更新/命令函数
    win-hal-its-deviceid.asm.txt   HalpItsFindDeviceID、IortGetNextNodeHeader
    win-hal-its-gicr.asm.txt       HalpGic3* 中与 GICR / LPI 相关的函数（PROPBASER/PENDBASER/EnableLPIs、LPI 属性表）
    win-hal-its-helpers.asm.txt    ExtEnvAllocatePhysicalMemory/FreePhysicalMemory/MapIoSpace/AllocateMemory、
                                   HalpIommuInitializeAll（调用 ITS Initialize 回调处）
    win-hal-its-xref.txt           win-hal-its-xref.py 的交叉引用扫描结果（附 cdb ln 解析出的函数名）
  上述文本文件在运行本脚本后生成，未随仓库提交；分析结论见 notes\its\win-hal-its-analysis.md。
  限制：win-hal-its-xref.py 与字面量偏移针对特定内核构建，换用其他版本时需同步更新。

.EXAMPLE
  pwsh -File notes/its/win-hal-its-dump.ps1 -Image C:\symcache\ntkrnlmp.exe\<build-id>\ntkrnlmp.exe -SymCache C:\symcache
#>
param(
  [Parameter(Mandatory = $true)][string]$Image,
  [string]$SymCache = (Join-Path $PSScriptRoot 'symcache'),
  [string]$SymPath = '',
  [string]$OutDir = $PSScriptRoot,
  [string]$Cdb = '',
  [string]$Python = 'python'
)

$ErrorActionPreference = 'Stop'
if (-not (Test-Path -LiteralPath $Image -PathType Leaf)) {
  throw "Kernel image not found: $Image (pass -Image <path-to-ntkrnlmp.exe>)"
}
if (-not (Test-Path -LiteralPath $SymCache -PathType Container)) {
  throw "Symbol cache directory not found: $SymCache (create it or pass -SymCache <dir>)"
}
if (-not $SymPath) { $SymPath = "srv*$SymCache" }
if (-not $Cdb) {
  $cmd = Get-Command cdb.exe -ErrorAction SilentlyContinue
  if ($cmd) {
    $Cdb = $cmd.Source
  } else {
    $candidates = @(
      'C:\Program Files (x86)\Windows Kits\10\Debuggers\arm64\cdb.exe',
      'C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe',
      'C:\Program Files\Windows Kits\10\Debuggers\arm64\cdb.exe',
      'C:\Program Files\Windows Kits\10\Debuggers\x64\cdb.exe'
    )
    $Cdb = $candidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
  }
}
if (-not $Cdb -or -not (Test-Path -LiteralPath $Cdb -PathType Leaf)) {
  throw 'cdb.exe not found in PATH or standard Windows Kits locations; pass -Cdb <path-to-cdb.exe>'
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$symRoot = (Resolve-Path -LiteralPath $SymCache).Path

function Invoke-CdbRaw([string]$cmds) {
  $out = & $Cdb -z $Image -y $SymPath -c ".echo ==BEGIN; $cmds; .echo ==END; q" 2>&1 | ForEach-Object { "$_" }
  # 第一行是 cdb 回显的初始命令（里面也含 ==BEGIN），取最后一个以 ==BEGIN 开头的行之后的内容
  $i = [array]::LastIndexOf($out, ($out | Where-Object { $_ -match '^==BEGIN' } | Select-Object -Last 1))
  if ($i -lt 0) { throw 'cdb produced no output' }
  $out[($i + 1)..($out.Count - 1)] | Where-Object { $_ -notmatch 'NatVis script unloaded|^\s*$|^==END|^quit:' } |
    ForEach-Object { $_ -replace [regex]::Escape($symRoot), '<symcache>' }   # 输出中不留本机路径
}

function Invoke-CdbDump([string]$name, [string]$cmds) {
  $body = Invoke-CdbRaw $cmds
  $body | Out-File -Encoding utf8 (Join-Path $OutDir $name)
  '{0,-42} {1,5} lines' -f $name, $body.Count
}

function Get-UfCmds([string[]]$fns) { ($fns | ForEach-Object { ".echo ==FN $_; uf $m!$_" }) -join '; ' }

$m = 'ntkrnlmp'

Invoke-CdbDump 'win-hal-its-types.asm.txt' (@(
  ".echo ==VERSION; lmvm $m",
  ".echo ==_GIC3_DATA; dt $m!_GIC3_DATA",
  ".echo ==_GIC3_LOCALUNIT_INFO; dt $m!_GIC3_LOCALUNIT_INFO",
  ".echo ==_LPI_CONFIG_TABLE_ENTRY; dt $m!_LPI_CONFIG_TABLE_ENTRY",
  ".echo ==_GIC_ITS; dt -v $m!_GIC_ITS",
  ".echo ==_ITS_DATA; dt -v $m!_ITS_DATA",
  ".echo ==_GITS_TABLE_INFO; dt -v $m!_GITS_TABLE_INFO",
  ".echo ==_GITS_TYPER_REGISTER; dt -b $m!_GITS_TYPER_REGISTER",
  ".echo ==_GIC3_PERSISTED_DATA_INFO; dt -v $m!_GIC3_PERSISTED_DATA_INFO",
  ".echo ==_MEMORY_CACHING_TYPE; dt $m!_MEMORY_CACHING_TYPE",
  ".echo ==_HAL_EXTENSION_ENVIRONMENT; dt $m!_HAL_EXTENSION_ENVIRONMENT",
  ".echo ==HalpItsReadableRanges (offset,length pairs); dd $m!HalpItsReadableRanges L0xC",
  ".echo ==HalpGic3 globals (?? = BSS, zero at load); db $m!HalpGic3LpiSupported L0x18",
  ".echo ==LN misc; ln 0x140c55228; ln 0x140e058d8; ln 0x140497f98; ln 0x1404ad698",
  ".echo ==HalpIts*; x $m!HalpIts*",
  ".echo ==HalpGic3*; x $m!HalpGic3*",
  ".echo ==*Iort*; x $m!*Iort*"
) -join '; ')

Invoke-CdbDump 'win-hal-its-literals.asm.txt' (@(
  ".echo ==HalpItsInitialize+0x2b8 (CmdQ size/align, BASER template, BASER keep-mask, 'Its ' tag); dq $m!HalpItsInitialize+0x2b8 L4",
  ".echo ==HalpItsDiscover+0x270 (IOMMU iface version/size, ext size); dq $m!HalpItsDiscover+0x270 L2; dd $m!HalpItsDiscover+0x280 L1",
  ".echo ==HalpItsValidateIts+0x100 (status codes); dd $m!HalpItsValidateIts+0x100 L4",
  ".echo ==HalpItsAllocateDeviceTable+0x110; dd $m!HalpItsAllocateDeviceTable+0x110 L1",
  ".echo ==HalpItsAllocateCollectionTable+0x150; dd $m!HalpItsAllocateCollectionTable+0x150 L1",
  ".echo ==HalpItsUpdateDeviceTableEntry+0xb8; dq $m!HalpItsUpdateDeviceTableEntry+0xb8 L5",
  ".echo ==HalpItsAllocateRemappingTableEntry+0x2c8; dd $m!HalpItsAllocateRemappingTableEntry+0x2c8 L2",
  ".echo ==HalpItsFindDeviceID+0x198; dd $m!HalpItsFindDeviceID+0x198 L2",
  ".echo ==HalpGic3InitializeLocalUnit+0x510 (PROPBASER tmpl, PENDBASER tmpl, 'Gic3' tag, status); dq $m!HalpGic3InitializeLocalUnit+0x510 L3; dd $m!HalpGic3InitializeLocalUnit+0x528 L3",
  ".echo ==HalpGic3RegisterIoUnit+0x418 (status codes at +0x430); dq $m!HalpGic3RegisterIoUnit+0x418 L3; dd $m!HalpGic3RegisterIoUnit+0x430 L3",
  ".echo ==HalpGic3Discover+0x1c0; dd $m!HalpGic3Discover+0x1c0 L2",
  ".echo ==HalpGic3SetLineState+0x388; dq $m!HalpGic3SetLineState+0x388 L2; dd $m!HalpGic3SetLineState+0x398 L1"
) -join '; ')

$initFns = 'HalpItsDiscover', 'HalpItsValidateIts', 'HalpItsInitialize', 'HalpItsConfigureSettings',
           'HalpItsGetTablePageSize', 'HalpItsAllocateDeviceTable', 'HalpItsAllocateCollectionTable',
           'HalpItsUpdateTranslationTableRegister', 'HalpItsDeinitialize', 'HalpItsCaptureGlobalCrashdumpState'
Invoke-CdbDump 'win-hal-its-init.asm.txt' (Get-UfCmds $initFns)

$cmdFns = 'HalpItsExecuteCommand', 'HalpItsUpdateDeviceTable', 'HalpItsUpdateDeviceTableEntry',
          'HalpItsUpdateInterruptTranslationTableEntry', 'HalpItsUpdateCollectionTableEntry',
          'HalpItsAllocateRemappingTableEntry', 'HalpItsFreeRemappingTableEntry', 'HalpItsUpdateRemappingTableEntry',
          'HalpItsUpdateRemappingDestination', 'HalpItsSetLpiPending'
Invoke-CdbDump 'win-hal-its-command.asm.txt' (Get-UfCmds $cmdFns)

Invoke-CdbDump 'win-hal-its-deviceid.asm.txt' (Get-UfCmds 'HalpItsFindDeviceID', 'IortGetNextNodeHeader')

$gicrFns = 'HalpGic3InitializeLocalUnit', 'HalpGic3DeinitializeLocalUnit', 'HalpGic3FindRedistributor',
           'HalpGic3QueryLocalUnitInfo', 'HalpGic3InitializeIoUnit', 'HalpGic3Discover', 'HalpGic3ValidateIoUnit',
           'HalpGic3RegisterIoUnit', 'HalpGic3InitializePersistedData', 'HalpGic3SetLineState', 'HalpGic3SetPriority',
           'HalpGic3RequestInterrupt', 'HalpGic3GenerateMessage', 'HalpGic3SoftRebootCallback',
           'HalpGic3QueryPendingState', 'HalpGic3DeinitializeIoUnit'
Invoke-CdbDump 'win-hal-its-gicr.asm.txt' (Get-UfCmds $gicrFns)

$helperFns = 'ExtEnvAllocatePhysicalMemory', 'ExtEnvFreePhysicalMemory', 'ExtEnvMapIoSpace', 'ExtEnvAllocateMemory',
             'HalpIommuInitializeAll'
Invoke-CdbDump 'win-hal-its-helpers.asm.txt' (Get-UfCmds $helperFns)

# 交叉引用：python 线性扫描（ADRP+LDR/STR/ADD、BL、DC/IC），再用 cdb ln 给每个地址配函数名
$xrefPy = Join-Path $PSScriptRoot 'win-hal-its-xref.py'
$raw = & $Python -P $xrefPy $Image
$sites = $raw | Where-Object { $_ -match '^[0-9a-f]+ ' } | ForEach-Object { ($_ -split ' ')[0] } | Sort-Object -Unique
$fn = @{}
for ($k = 0; $k -lt $sites.Count; $k += 40) {
  $chunk = $sites[$k..([Math]::Min($k + 39, $sites.Count - 1))]
  $lines = Invoke-CdbRaw (($chunk | ForEach-Object { ".echo ==LN $_; ln 0x$_" }) -join '; ')
  $cur = $null
  foreach ($l in $lines) {
    if ($l -match '^==LN ([0-9a-f]+)') { $cur = $Matches[1]; continue }
    if ($cur -and -not $fn.ContainsKey($cur) -and $l -match '^\([0-9a-f`]+\)\s+(\S+)') { $fn[$cur] = $Matches[1] }
  }
}
$xref = $raw | ForEach-Object {
  if ($_ -match '^([0-9a-f]+) ') { '{0,-58} {1}' -f $_, $(if ($fn[$Matches[1]]) { "; in $($fn[$Matches[1]])" } else { '' }) } else { $_ }
}
$xref | Out-File -Encoding utf8 (Join-Path $OutDir 'win-hal-its-xref.txt')
'{0,-42} {1,5} lines' -f 'win-hal-its-xref.txt', $xref.Count

Get-FileHash -Algorithm SHA256 $Image | ForEach-Object { 'image sha256 {0}' -f $_.Hash.ToLower() }
