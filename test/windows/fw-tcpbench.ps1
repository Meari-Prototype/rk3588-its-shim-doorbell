# fw-tcpbench.ps1：添加或删除 tcp-bench.ps1 所需的临时入站防火墙规则：只允许来自
# 一个远端地址、到一个本地端口的 TCP。-Add 打印该规则；-Remove 删除所有使用该显示名的规则并确认已清空。
param(
  [switch]$Add,
  [switch]$Remove,
  [string]$RemoteAddress,
  [int]$Port = 5201,
  [ValidateSet('Private', 'Domain', 'Public', 'Any')][string]$Profile = 'Private'
)
$ErrorActionPreference = 'Stop'
$name = 'rk3588-its-shim-doorbell tcp-bench (temporary)'
if ($Add -eq $Remove) { throw 'choose -Add or -Remove' }
if ($Add) {
  if (-not $RemoteAddress) { throw '-RemoteAddress is required' }
  Get-NetFirewallRule -DisplayName $name -ErrorAction SilentlyContinue | Remove-NetFirewallRule
  New-NetFirewallRule -DisplayName $name -Direction Inbound -Action Allow -Protocol TCP -LocalPort $Port `
    -RemoteAddress $RemoteAddress -Profile $Profile | Out-Null
} else {
  Get-NetFirewallRule -DisplayName $name -ErrorAction SilentlyContinue | Remove-NetFirewallRule
}
$r = @(Get-NetFirewallRule -DisplayName $name -ErrorAction SilentlyContinue)
if ($r) {
  foreach ($x in $r) {
    $p = $x | Get-NetFirewallPortFilter; $f = $x | Get-NetFirewallAddressFilter
    'rule present: {0} | {1} {2} | {3} local port {4} | remote {5} | profile {6}' -f $x.DisplayName, $x.Direction, $x.Action, $p.Protocol, $p.LocalPort, $f.RemoteAddress, $x.Profile
  }
} else { "rule present: none ($name)" }
