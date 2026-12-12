#pragma once

// 线程/进程绑核。冷路径：只在启动时调用一次。
//
// 目的：把撮合线程固定在独占核上，消除调度抖动与跨核迁移。这是 p99.9 达标的
// 前提——未绑核时同配置不同轮次间尾延时波动可达 50%（见 docs/06 §2.1）。
//
// 平台差异：
//   - Windows：SetThreadAffinityMask（单核掩码）+ SetPriorityClass/SetThreadPriority。
//     本机是 P+E 混合架构，绑到 E 核吞吐会掉数倍，应选 P 核。
//   - Linux：pthread_setaffinity_np + sched_setscheduler(SCHED_FIFO)。
//     SCHED_FIFO 需要 CAP_SYS_NICE 或 root，失败时只绑核不设实时优先级。

#include <cstdint>
#include <string>
#include <vector>

namespace zrm::affinity {

// 逻辑核总数。
std::uint32_t cpu_count() noexcept;

// 把当前线程绑到指定逻辑核。成功返回 true；失败返回 false 并在 err 中说明。
// cpu < 0 表示不绑（由 OS 调度）。
bool pin_current_thread(int cpu, std::string& err);

// 把当前线程设为高优先级（Windows：THREAD_PRIORITY_TIME_CRITICAL；
// Linux：SCHED_FIFO 最高优先级）。失败返回 false（权限不足时常见）。
bool set_realtime_priority(std::string& err);

// 尽力选一个 P 核（性能核）。混合架构上返回首个 P 核；否则返回 0。
// 仅 Windows 能真正识别（读 EfficiencyClass）；Linux 返回 0。
int preferred_performance_core() noexcept;

// 列出可选核。Windows 能标记哪些是 P 核；Linux 全部标为 P。
struct CpuInfo {
    std::uint32_t index = 0;
    bool          performance = true;
};
std::vector<CpuInfo> cpus() noexcept;

}  // namespace zrm::affinity
