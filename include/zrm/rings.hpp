#pragma once

// match_in / match_out：两个 zrqueue SPSC 环。
// 选 SpscRingBuffer 的理由：存储是内联数组、预构造、预触页，不含指针，
// 可以整体放进共享内存段并映射到不同虚拟地址（跨进程）。
// SpscHeapQueue 内部持有指针，不能放进共享内存。

#include "zrqueue.h"

#include "zrm/messages.hpp"

namespace zrm {

inline constexpr std::uint32_t kMatchInCap  = 1u << 16;  // 65536 条命令，4 MiB
inline constexpr std::uint32_t kMatchOutCap = 1u << 16;  // 65536 条事件，4 MiB

// match_in：网关/定序进程（唯一生产者）→ 撮合进程（唯一消费者）。
using MatchIn = zrqueue::SpscRingBuffer<OrderRequest, kMatchInCap>;

// match_out：撮合进程（唯一生产者）→ 发布进程（唯一消费者）。
using MatchOut = zrqueue::SpscRingBuffer<ExecutionReport, kMatchOutCap>;

// 空转时的自旋策略。独占核用 SpinPause；超卖或 VM 用 SpinYield。
using SpinPause = zrqueue::SpinPause;
using SpinYield = zrqueue::SpinYield;

}  // namespace zrm
