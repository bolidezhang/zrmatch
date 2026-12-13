# isolate_core.ps1 —— Windows 上为撮合核降低中断/调度干扰

方案 C 的 Windows 部分。目标是减少落在撮合核（默认 core 12）及其 SMT 兄弟核
（12/13）上的**设备中断**与**时钟 tick**，这是 p99.9 尾抖动的直接来源。

## 实测背景

`Get-Counter` 测得：matcher 空闲时 core 12 中断约 60/s，**满载时升到约 590–3000/s**
（动态时钟 tick + 设备中断）。每次中断都会短暂打断撮合线程。空的 `rdtsc` 成对测量
p99.9 已达 22.7ns、max 达 21µs——这是 OS 层的抖动地板，代码无法消除。

## 用法（管理员 PowerShell）

```powershell
# 1) 诊断（不需要管理员）：拓扑 / SMT 兄弟 / 每核中断 DPC / 设备亲和 / 定时器
.\isolate_core.ps1 -Diagnose -MatcherCpu 12

# 2) 预览会改哪些设备（管理员，不实际写入）
.\isolate_core.ps1 -Apply -MatcherCpu 12 -WhatIf

# 3) 实际应用（管理员）：备份 → 迁移设备中断 → 设 GlobalTimerResolutionRequests=1
.\isolate_core.ps1 -Apply -MatcherCpu 12

# 4) 重启后验证中断是否迁走
.\isolate_core.ps1 -Diagnose -MatcherCpu 12

# 5) 回滚（管理员，需指定备份文件；改回注册表后重启生效）
.\isolate_core.ps1 -Rollback -BackupPath .\isolate_backup_YYYYMMDD_HHMMSS.json
```

只迁移特定厂商的设备（更安全）：

```powershell
.\isolate_core.ps1 -Apply -MatcherCpu 12 -DeviceFilter "*VEN_8086*" -WhatIf
```

## 脚本做了什么

| 项 | 机制 | 生效 | 风险 |
|---|---|---|---|
| 设备中断迁移 | 写 `Enum\PCI\...\Affinity Policy`：`DevicePolicy=5`（指定处理器）+ `AssignmentSetOverride`=排除 12/13 后的掩码 | 重启或禁用/启用设备 | 迁移关键设备（存储/GPU）可能影响稳定性，先用 `-WhatIf` 看清单 |
| 时钟 tick | `GlobalTimerResolutionRequests=1`（HKLM kernel），让所有进程遵守最高定时器精度请求 | 重启 | 低；可能略增功耗 |
| 备份/回滚 | 改动前把所有原值写入 JSON，`-Rollback` 逐项还原 | — | — |

## 局限（必须知道）

- **Windows 没有 Linux `isolcpus` 那样的内核级核隔离**。本脚本只能"把干扰移走"，
  无法保证撮合核绝对不被系统线程调度。Windows 的中断亲和也不如 Linux 彻底。
- **真正的 p99.9 < 100ns 需要 Linux 裸金属**：`isolcpus` + `nohz_full` + `rcu_nocbs`
  + `irqaffinity` + `mlockall` + `SCHED_FIFO`。本脚本只是 Windows 下能做的部分。
- 改动需**重启**才完全生效；验证前先跑基准取基线。

## 建议流程

1. 先跑基线：`zrmatch ... matcher --cpu 12 --realtime` + `zrm_xbench --mode latency --reps 7 --cpu 10 --realtime`。
2. `-Apply -MatcherCpu 12 -WhatIf` 看会改哪些设备，确认无误再去掉 `-WhatIf`。
3. 重启，`-Diagnose` 确认 core 12/13 中断率下降。
4. 再跑同一基准，对比 p50/p99/p99.9/max。
5. 不理想就 `-Rollback` + 重启。
