// 绑核的跨平台实现。冷路径：只在进程/线程启动时调用。

#include "zrm/affinity.hpp"

#include <string>
#include <vector>

#if defined(_WIN32)
    #define WIN32_LEAN_AND_MEAN
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#else
    #include <cerrno>
    #include <cstring>
    #include <pthread.h>
    #include <sched.h>
    #include <unistd.h>
#endif

namespace zrm::affinity {

#if defined(_WIN32)

namespace {

std::string win_error(const char* what) {
    const DWORD e = GetLastError();
    return std::string(what) + " (GetLastError=" +
           std::to_string(static_cast<unsigned long>(e)) + ")";
}

// 处理器拓扑：每个逻辑处理器是否为 P 核。
//
// EfficiencyClass 的语义：**数值越大性能越高**（Windows 定义，0 表示最高能效、
// 最低性能）。所以"P 核"是 EfficiencyClass 最大的那一档，不是 0。
// 非混合架构上所有核的 EfficiencyClass 都是 0，此时无法区分，全部视为 P。
//
// 一个物理核可能带多个逻辑处理器（SMT）；按掩码里的位号逐个登记，
// 位号即系统逻辑处理器编号，不能另起计数器。
std::vector<CpuInfo> query_topology() {
    std::vector<CpuInfo> out;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len == 0) {
        const DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        for (DWORD i = 0; i < n; ++i) {
            out.push_back(CpuInfo{i, true});
        }
        return out;
    }
    std::vector<unsigned char> buf(len);
    if (GetLogicalProcessorInformationEx(RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len) == 0) {
        const DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        for (DWORD i = 0; i < n; ++i) {
            out.push_back(CpuInfo{i, true});
        }
        return out;
    }

    // 先收集每个物理核的 EfficiencyClass，找出最大值作为 P 核的判据。
    struct RawCore {
        std::uint32_t logical;
        BYTE          eff;
    };
    std::vector<RawCore> raw;
    BYTE max_eff = 0;
    std::size_t off = 0;
    while (off < len) {
        const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
            buf.data() + off);
        const BYTE eff = info->Processor.EfficiencyClass;
        if (eff > max_eff) {
            max_eff = eff;
        }
        const GROUP_AFFINITY& ga = info->Processor.GroupMask[0];
        for (int bit = 0; bit < 64; ++bit) {
            if ((ga.Mask >> bit) & 1u) {
                raw.push_back(RawCore{static_cast<std::uint32_t>(bit), eff});
            }
        }
        off += info->Size;
    }
    if (raw.empty()) {
        const DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        for (DWORD i = 0; i < n; ++i) {
            out.push_back(CpuInfo{i, true});
        }
        return out;
    }

    // max_eff == 0 说明不是混合架构（或所有核同级），全部视为 P 核。
    for (const RawCore& r : raw) {
        out.push_back(CpuInfo{r.logical, max_eff == 0 || r.eff == max_eff});
    }
    return out;
}

}  // namespace

std::uint32_t cpu_count() noexcept {
    return static_cast<std::uint32_t>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
}

std::vector<CpuInfo> cpus() noexcept {
    return query_topology();
}

bool pin_current_thread(int cpu, std::string& err) {
    if (cpu < 0) {
        return true;
    }
    const DWORD_PTR mask = DWORD_PTR{1} << cpu;
    if (SetThreadAffinityMask(GetCurrentThread(), mask) == 0) {
        err = win_error("SetThreadAffinityMask failed");
        return false;
    }
    return true;
}

bool set_realtime_priority(std::string& err) {
    if (SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) == 0) {
        err = win_error("SetThreadPriority failed");
        return false;
    }
    return true;
}

int preferred_performance_core() noexcept {
    for (const CpuInfo& c : query_topology()) {
        if (c.performance) {
            return static_cast<int>(c.index);
        }
    }
    return 0;
}

#else  // POSIX

std::uint32_t cpu_count() noexcept {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<std::uint32_t>(n) : 1u;
}

std::vector<CpuInfo> cpus() noexcept {
    std::vector<CpuInfo> out;
    const std::uint32_t n = cpu_count();
    for (std::uint32_t i = 0; i < n; ++i) {
        out.push_back(CpuInfo{i, true});
    }
    return out;
}

bool pin_current_thread(int cpu, std::string& err) {
    if (cpu < 0) {
        return true;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    const int rc = pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    if (rc != 0) {
        err = std::string("pthread_setaffinity_np failed: ") + std::strerror(rc);
        return false;
    }
    return true;
}

bool set_realtime_priority(std::string& err) {
    sched_param sp{};
    sp.sched_priority = sched_get_priority_max(SCHED_FIFO);
    const int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != 0) {
        err = std::string("pthread_setschedparam(SCHED_FIFO) failed: ") + std::strerror(rc) +
              " (needs CAP_SYS_NICE or root)";
        return false;
    }
    return true;
}

int preferred_performance_core() noexcept {
    return 0;
}

#endif

}  // namespace zrm::affinity
