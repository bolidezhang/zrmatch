# isolate_core.ps1 —— 方案 C（Windows 部分）：为撮合核降低中断/调度干扰
#
# 背景：实测 matcher 满载时，其所在核的时钟中断率从 ~60/s 升到 ~590/s；
# 设备中断、动态时钟 tick 都会打断撮合线程，是 p99.9 尾抖动的直接来源。
# 本脚本做三件事（按可回滚程度排序）：
#   1) 诊断：拓扑 / SMT 兄弟核 / 每核中断与 DPC / 设备中断亲和现状。
#   2) 设备中断迁移：把 PCI 设备中断从"撮合核 + 其 SMT 兄弟核"移走（写注册表，需重启或禁用/启用设备生效）。
#   3) 定时器：GlobalTimerResolutionRequests=1，让所有进程遵守最高定时器精度请求（减少 tick 抖动）。
#
# 用法（必须管理员 PowerShell）：
#   .\isolate_core.ps1 -Diagnose
#   .\isolate_core.ps1 -Apply -MatcherCpu 12
#   .\isolate_core.ps1 -Rollback -BackupPath .\isolate_backup_20261213.json
#
# 注意：
#   - 注册表/定时器改动需重启（或禁用再启用对应设备）才完全生效。
#   - 中断迁移对存储/网卡等关键设备有风险；脚本先备份，-Rollback 可还原。
#   - Windows 无 Linux isolcpus 那样的内核级核隔离；本脚本只能"把干扰移走"，
#     无法保证撮合核绝对不被系统线程调度。真达标仍建议 Linux 裸金属。

[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [switch]$Diagnose,
    [switch]$Apply,
    [switch]$Rollback,
    [int]$MatcherCpu = 12,
    [string]$BackupPath = "",
    [string]$DeviceFilter = "*"   # 只迁移匹配的 PCI 实例（默认全部）；例如 "*VEN_8086*"
)

$ErrorActionPreference = "Stop"

function Assert-Admin {
    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
    if (-not $isAdmin) {
        Write-Host "需要管理员权限。请以管理员身份打开 PowerShell 后重试。" -ForegroundColor Red
        exit 1
    }
}

function Get-SmtSiblings {
    # 用 GetLogicalProcessorInformation 的 RelationProcessorCore 枚举物理核与其逻辑核集合。
    $sig = @'
using System;
using System.Runtime.InteropServices;
public class LPI {
  [StructLayout(LayoutKind.Sequential)]
  public struct SYSTEM_LOGICAL_PROCESSOR_INFORMATION {
    public UIntPtr ProcessorMask;
    public int Relationship;
    public ulong Reserved1;
    public ulong Reserved2;
  }
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool GetLogicalProcessorInformation(IntPtr Buffer, ref uint ReturnedLength);
}
'@
    if (-not ("LPI" -as [type])) { Add-Type -TypeDefinition $sig }
    $len = 0
    [void][LPI]::GetLogicalProcessorInformation([IntPtr]::Zero, [ref]$len)
    $buf = [Runtime.InteropServices.Marshal]::AllocHGlobal($len)
    try {
        [void][LPI]::GetLogicalProcessorInformation($buf, [ref]$len)
        $sz = [Runtime.InteropServices.Marshal]::SizeOf([type]'LPI+SYSTEM_LOGICAL_PROCESSOR_INFORMATION')
        $n = $len / $sz
        $pairs = @()
        for ($i = 0; $i -lt $n; $i++) {
            $p = [IntPtr]::Add($buf, $i * $sz)
            $s = [Runtime.InteropServices.Marshal]::PtrToStructure($p, [type]'LPI+SYSTEM_LOGICAL_PROCESSOR_INFORMATION')
            if ($s.Relationship -eq 0) {  # RelationProcessorCore
                $m = [uint64]$s.ProcessorMask
                $cpus = @()
                for ($b = 0; $b -lt 64; $b++) { if (($m -shr $b) -band 1) { $cpus += $b } }
                $pairs += ,$cpus
            }
        }
        return $pairs
    } finally {
        [Runtime.InteropServices.Marshal]::FreeHGlobal($buf)
    }
}

function Show-Diagnose {
    Write-Host "=== 拓扑 ===" -ForegroundColor Cyan
    $os = Get-CimInstance Win32_OperatingSystem
    $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
    $nlog = (Get-CimInstance Win32_ComputerSystem).NumberOfLogicalProcessors
    Write-Host ("OS  : {0} build {1}" -f $os.Caption, $os.BuildNumber)
    Write-Host ("CPU : {0}, 逻辑核 {1}" -f $cpu.Name, $nlog)

    Write-Host "`n=== 物理核 / SMT 兄弟 ===" -ForegroundColor Cyan
    $siblings = Get-SmtSiblings
    for ($i = 0; $i -lt $siblings.Count; $i++) {
        $cpus = $siblings[$i]
        $tag = if ($cpus.Count -gt 1) { "SMT 对" } else { "单线程核" }
        Write-Host ("core {0,2}: [{1}]  {2}" -f $i, ($cpus -join ","), $tag)
    }

    $sib = $siblings | Where-Object { $_ -contains $MatcherCpu } | Select-Object -First 1
    Write-Host ("`n撮合核 {0} 的兄弟核集合: [{1}]" -f $MatcherCpu, ($sib -join ","))

    Write-Host "`n=== 每核中断 / DPC（3 秒采样，最后一帧）===" -ForegroundColor Cyan
    $ctrs = @()
    foreach ($c in $sib) {
        $ctrs += "\Processor Information(0,$c)\Interrupts/sec"
        $ctrs += "\Processor Information(0,$c)\% DPC Time"
        $ctrs += "\Processor Information(0,$c)\% Interrupt Time"
    }
    try {
        $s = Get-Counter -Counter $ctrs -SampleInterval 1 -MaxSamples 3 -ErrorAction Stop
        $s[-1].CounterSamples | ForEach-Object { Write-Host ("{0} = {1:N2}" -f $_.Path, $_.CookedValue) }
    } catch {
        Write-Host "读取计数器失败: $_" -ForegroundColor Yellow
    }

    Write-Host "`n=== PCI 设备中断亲和现状（前 20）===" -ForegroundColor Cyan
    $root = "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI"
    $shown = 0
    Get-ChildItem $root -ErrorAction SilentlyContinue | ForEach-Object {
        if ($shown -ge 20) { return }
        $ap = Join-Path $_.PSPath "Device Parameters\Interrupt Management\Affinity Policy"
        if (Test-Path $ap) {
            $props = Get-ItemProperty $ap -ErrorAction SilentlyContinue
            $set = if ($props.AssignmentSetOverride) { ([BitConverter]::ToString($props.AssignmentSetOverride)) } else { "(默认)" }
            $pol = if ($null -ne $props.DevicePolicy) { $props.DevicePolicy } else { "?" }
            Write-Host ("{0}`n    DevicePolicy={1}  AssignmentSetOverride={2}" -f $_.PSChildName, $pol, $set)
            $shown++
        }
    }
    if ($shown -eq 0) { Write-Host "未发现带 Affinity Policy 键的设备（多数设备用默认策略）。" -ForegroundColor Yellow }

    Write-Host "`n=== 定时器相关 BCD ===" -ForegroundColor Cyan
    bcdedit /enum "{current}" 2>$null | Select-String -Pattern "useplatformclock|disabledynamictick|tscsyncpolicy|hypervisorlaunchtype"
    $gtr = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\kernel" -Name GlobalTimerResolutionRequests -ErrorAction SilentlyContinue).GlobalTimerResolutionRequests
    Write-Host ("GlobalTimerResolutionRequests = {0}" -f ($(if ($null -ne $gtr) { $gtr } else { "未设置" })))
}

function Apply-Changes {
    Assert-Admin
    $stamp = Get-Date -Format "yyyyMMdd_HHmmss"
    if ([string]::IsNullOrWhiteSpace($BackupPath)) { $BackupPath = ".\isolate_backup_$stamp.json" }

    $siblings = Get-SmtSiblings
    $sib = $siblings | Where-Object { $_ -contains $MatcherCpu } | Select-Object -First 1
    $exclude = @($MatcherCpu) + $sib | Sort-Object -Unique

    $nlog = (Get-CimInstance Win32_ComputerSystem).NumberOfLogicalProcessors
    $fullMask = ([int64]1 -shl $nlog) - 1
    $mask = $fullMask
    foreach ($c in $exclude) { $mask = $mask -band (-bnot ([int64](1 -shl $c))) }
    $maskBytes = [BitConverter]::GetBytes([uint64]$mask)

    Write-Host ("撮合核 {0}，排除集合 [{1}]，中断目标掩码 0x{2:X}" -f $MatcherCpu, ($exclude -join ","), $mask) -ForegroundColor Cyan

    $backup = @{ timestamp = $stamp; matcherCpu = $MatcherCpu; exclude = $exclude; mask = $mask;
                 gtrPrev = $null; devices = @() }

    # 1) GlobalTimerResolutionRequests
    $kpath = "HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\kernel"
    $prev = (Get-ItemProperty $kpath -Name GlobalTimerResolutionRequests -ErrorAction SilentlyContinue).GlobalTimerResolutionRequests
    $backup.gtrPrev = $prev
    if ($PSCmdlet.ShouldProcess("GlobalTimerResolutionRequests", "设为 1（重启生效）")) {
        Set-ItemProperty $kpath -Name GlobalTimerResolutionRequests -Value 1 -Type DWord
        Write-Host "已设 GlobalTimerResolutionRequests=1（重启后生效）" -ForegroundColor Green
    }

    # 2) 设备中断亲和
    $root = "HKLM:\SYSTEM\CurrentControlSet\Enum\PCI"
    $changed = 0; $skipped = 0
    Get-ChildItem $root -ErrorAction SilentlyContinue | ForEach-Object {
        if ($_.PSChildName -notlike $DeviceFilter) { return }
        $im = Join-Path $_.PSPath "Device Parameters\Interrupt Management"
        $ap = Join-Path $im "Affinity Policy"
        $props = Get-ItemProperty $ap -ErrorAction SilentlyContinue
        $prevPol = $null; $prevSet = $null
        if ($props) { $prevPol = $props.DevicePolicy; $prevSet = $props.AssignmentSetOverride }
        try {
            if ($PSCmdlet.ShouldProcess($_.PSChildName, "迁移中断到 0x$('{0:X}' -f $mask)")) {
                if (-not (Test-Path $ap)) { New-Item -Path $ap -Force | Out-Null }
                # DevicePolicy=5 (IrqPolicySpecifiedProcessors), AssignmentSetOverride=掩码字节
                New-ItemProperty -Path $ap -Name DevicePolicy -PropertyType DWord -Value 5 -Force | Out-Null
                New-ItemProperty -Path $ap -Name AssignmentSetOverride -PropertyType Binary -Value $maskBytes -Force | Out-Null
                $backup.devices += @{ inst = $_.PSChildName; ap = $ap; prevPolicy = $prevPol; prevSet = $(if ($prevSet) { [Convert]::ToBase64String($prevSet) } else { $null }) }
                $changed++
            }
        } catch {
            $skipped++
        }
    }
    Write-Host ("设备中断迁移：已改 {0} 个，跳过 {1} 个（需重启/重载设备生效）" -f $changed, $skipped) -ForegroundColor Green

    $backup | ConvertTo-Json -Depth 6 | Set-Content -Encoding UTF8 $BackupPath
    Write-Host ("备份已写入：{0}" -f (Resolve-Path $BackupPath)) -ForegroundColor Cyan
    Write-Host "`n下一步：重启后运行 .\isolate_core.ps1 -Diagnose 确认中断已迁走，再跑基准对比。" -ForegroundColor Yellow
}

function Rollback-Changes {
    Assert-Admin
    if ([string]::IsNullOrWhiteSpace($BackupPath) -or -not (Test-Path $BackupPath)) {
        Write-Host "-Rollback 需要有效的 -BackupPath" -ForegroundColor Red
        exit 1
    }
    $b = Get-Content $BackupPath -Raw | ConvertFrom-Json

    $kpath = "HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\kernel"
    if ($null -eq $b.gtrPrev) {
        Remove-ItemProperty $kpath -Name GlobalTimerResolutionRequests -ErrorAction SilentlyContinue
    } else {
        Set-ItemProperty $kpath -Name GlobalTimerResolutionRequests -Value ([int]$b.gtrPrev) -Type DWord
    }
    Write-Host "GlobalTimerResolutionRequests 已还原" -ForegroundColor Green

    $restored = 0
    foreach ($d in $b.devices) {
        try {
            $ap = $d.ap
            if ($null -eq $d.prevPolicy) {
                Remove-ItemProperty -Path $ap -Name DevicePolicy -ErrorAction SilentlyContinue
            } else {
                Set-ItemProperty -Path $ap -Name DevicePolicy -Value ([int]$d.prevPolicy) -Type DWord
            }
            if ($null -eq $d.prevSet) {
                Remove-ItemProperty -Path $ap -Name AssignmentSetOverride -ErrorAction SilentlyContinue
            } else {
                $bytes = [Convert]::FromBase64String($d.prevSet)
                Set-ItemProperty -Path $ap -Name AssignmentSetOverride -Value $bytes -Type Binary
            }
            $restored++
        } catch {
            Write-Host ("还原失败：{0}" -f $d.inst) -ForegroundColor Yellow
        }
    }
    Write-Host ("设备中断亲和已还原 {0} 个（需重启生效）" -f $restored) -ForegroundColor Green
}

# ---- 入口 ----
if ($Rollback) { Assert-Admin; Rollback-Changes; exit 0 }
if ($Apply)    { Apply-Changes; exit 0 }
Show-Diagnose
