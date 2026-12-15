#pragma once

// 基准共用的忙等策略。生产路径（src/service.cpp）用编译期策略 match_loop<SpinPause>，
// 不需要运行期切换；这里给基准的 --spin 选项用。

#include <string>
#include <thread>

#include "zrqueue.h"  // SpinPause / SpinYield / SpinNothing

namespace zrm::bench {

// 空转策略：pause（_mm_pause，默认）/ yield（让出）/ nothing（纯忙等）。
enum class SpinMode { Yield, Pause, Nothing };

template <class Policy>
inline void spin_hint() noexcept {
    Policy::hint();
}

// 忙等策略分派。默认 Pause；yield 会把线程交还调度器，尾延迟最差。
inline void latency_spin(SpinMode mode) noexcept {
    switch (mode) {
        case SpinMode::Pause:
            spin_hint<zrqueue::SpinPause>();
            break;
        case SpinMode::Nothing:
            spin_hint<zrqueue::SpinNothing>();
            break;
        case SpinMode::Yield:
        default:
            std::this_thread::yield();
            break;
    }
}

// 解析 --spin 的取值；不合法返回 false。
inline bool parse_spin(const std::string& s, SpinMode& out) noexcept {
    if (s == "yield") {
        out = SpinMode::Yield;
    } else if (s == "pause") {
        out = SpinMode::Pause;
    } else if (s == "nothing") {
        out = SpinMode::Nothing;
    } else {
        return false;
    }
    return true;
}

inline const char* spin_name(SpinMode mode) noexcept {
    switch (mode) {
        case SpinMode::Pause:
            return "pause";
        case SpinMode::Nothing:
            return "nothing";
        case SpinMode::Yield:
        default:
            return "yield";
    }
}

}  // namespace zrm::bench
