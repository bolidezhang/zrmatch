#pragma once

// 基准共用的计时原语。zrm_bench 与 zrm_micro 都用它，保证口径一致。
//
// 逐条计时夹住被测代码的起点与终点。serialized=true 时用序列化的 rdtsc：
//   起点 _mm_lfence(); __rdtsc()   —— lfence 保证被测代码不会提前到起点之前执行
//   终点 __rdtscp()                —— rdtscp 等前面指令全部完成后再读计数
// 普通 __rdtsc() 不序列化，乱序执行会让被测代码的一部分落在起点之前，测出的值偏小。
// 两种口径用 --timer 切换，可在同一台机器上直接 A/B 计时方式本身的影响。
//
// 序列化指令只在 x86 上可用；其他平台两种口径都退回 TscClock::now()。

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "zrm/cpu.hpp"

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    #include <intrin.h>
    #define ZRM_BENCH_SERIALIZED_TSC 1
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    #include <x86intrin.h>
    #define ZRM_BENCH_SERIALIZED_TSC 1
#else
    #define ZRM_BENCH_SERIALIZED_TSC 0
#endif

namespace zrm::bench {

// 计时起点：serialized 时先 lfence 再读计数。
inline std::uint64_t tsc_begin(bool serialized) noexcept {
#if ZRM_BENCH_SERIALIZED_TSC
    if (serialized) {
        _mm_lfence();
        return __rdtsc();
    }
#endif
    (void)serialized;
    return TscClock::now();
}

// 计时终点：serialized 时用 rdtscp 等待前面指令完成后读计数。
inline std::uint64_t tsc_end(bool serialized) noexcept {
#if ZRM_BENCH_SERIALIZED_TSC
    if (serialized) {
        unsigned aux = 0;
        const std::uint64_t t = __rdtscp(&aux);
        _mm_lfence();  // 阻止后续指令提前到读计数之前
        return t;
    }
#endif
    (void)serialized;
    return TscClock::now();
}

// 空测开销（tick）：连续夹住一个空操作，取中位数。作为逐条延迟的扣除基线。
// 逐条计时含两次读计数 + 序列化的固定成本，1 产品 p50 仅几十 ns，这部分占比不可忽略。
inline std::uint64_t measure_timer_overhead(bool serialized) {
    constexpr std::size_t kN = 200000;
    std::vector<std::uint64_t> v(kN);
    for (std::size_t i = 0; i < kN; ++i) {
        const std::uint64_t a = tsc_begin(serialized);
        const std::uint64_t b = tsc_end(serialized);
        v[i] = b - a;
    }
    std::sort(v.begin(), v.end());
    return v[kN / 2];
}

}  // namespace zrm::bench
