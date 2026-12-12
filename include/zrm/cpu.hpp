#pragma once

// 低频计时。撮合热路径不读时钟；统计输出与心跳的节拍靠每批读一次 TSC
// （约 1–2ns，非系统调用）。非 x86 平台退化为 steady_clock 纳秒，调用方式不变。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    #include <intrin.h>
    #define ZRM_HAVE_RDTSC 1
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    #define ZRM_HAVE_RDTSC 1
#else
    #define ZRM_HAVE_RDTSC 0
#endif

namespace zrm {

class TscClock {
public:
    // 冷路径：启动时校准一次（3 轮 × 20ms，取中位数）。
    static void calibrate() noexcept {
        if constexpr (kHasRdtsc) {
            double ticks_per_ns[kRounds] = {};
            for (double& s : ticks_per_ns) {
                const auto t0 = std::chrono::steady_clock::now();
                const std::uint64_t c0 = now();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                const std::uint64_t c1 = now();
                const auto t1 = std::chrono::steady_clock::now();
                const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
                s = (ns > 0.0) ? static_cast<double>(c1 - c0) / ns : 0.0;
            }
            std::sort(ticks_per_ns, ticks_per_ns + kRounds);
            ticks_per_ns_ = ticks_per_ns[kRounds / 2];
        }
    }

    // 单调计数：x86 为原始 TSC，其他平台为 steady_clock 纳秒。
    static std::uint64_t now() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
        return __rdtsc();
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
        return __builtin_ia32_rdtsc();
#else
        const auto d = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
#endif
    }

    // 毫秒 → now() 的计数单位。
    static std::uint64_t ticks_for_ms(std::uint32_t ms) noexcept {
        return static_cast<std::uint64_t>(static_cast<double>(ms) * 1.0e6 * ticks_per_ns_);
    }

    // 一个计数单位对应的纳秒数。
    static double ns_per_tick() noexcept {
        return ticks_per_ns_ > 0.0 ? 1.0 / ticks_per_ns_ : 0.0;
    }

    // 当前计数的低 32 位。事件里只存这 4 字节，消费端用 reconstruct() 补高位。
    static std::uint32_t now_low32() noexcept {
        return static_cast<std::uint32_t>(now());
    }

    // 用当前计数的高位补全低 32 位，还原完整的单调计数。
    //
    // 低 32 位每 2^32 个计数回绕一次；还原必须发生在产生后的 2^31 个计数内，
    // 否则无法判断属于哪一圈。窗口以计数为单位，换成墙钟时长取决于本机 TSC
    // 频率（3GHz 时约 0.7 秒）。在线消费（立即读环）远快于此；
    // 把低 32 位存盘后离线解析则不可靠。
    //
    // 若还原结果比当前计数还"未来"超过半圈，说明属于上一圈，回退一圈。
    static std::uint64_t reconstruct(std::uint32_t low32, std::uint64_t now_tsc) noexcept {
        const std::uint64_t v = (now_tsc & ~std::uint64_t{0xFFFFFFFFu}) | low32;
        if (v > now_tsc && v - now_tsc > 0x80000000ull) {
            return v - 0x100000000ull;
        }
        return v;
    }

    // 还原窗口（计数单位）：2^31。
    static constexpr std::uint64_t kReconstructWindow = 0x80000000ull;

private:
    static constexpr bool kHasRdtsc = (ZRM_HAVE_RDTSC != 0);
    static constexpr int  kRounds   = 3;

    static inline double ticks_per_ns_ = 1.0;  // 非 x86 平台：1 tick = 1ns
};

}  // namespace zrm
