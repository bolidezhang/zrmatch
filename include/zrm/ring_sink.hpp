#pragma once

// RingSink：把撮合事件零拷贝写进 match_out 环。
// 批量预留（alloc_bulk）→ 就地写 → 一次 commit；环满时自旋等待（成交事件不能丢），
// 停机时放弃剩余事件并计数。

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "zrm/rings.hpp"
#include "zrm/sink.hpp"

namespace zrm {

// 停机信号：进程级信号标志 + 段头里的对端请求。
struct StopToken {
    const std::atomic<bool>*          signal  = nullptr;
    const std::atomic<std::uint32_t>* request = nullptr;

    bool stop() const noexcept {
        if (signal != nullptr && signal->load(std::memory_order_relaxed)) {
            return true;
        }
        return request != nullptr && request->load(std::memory_order_relaxed) != 0;
    }
};

template <class Ring, class Spin>
class RingSink : public ReportSinkBase<RingSink<Ring, Spin>> {
public:
    RingSink(Ring& ring, StopToken stop) noexcept : ring_(ring), stop_(stop) {}

    // 更换停机信号。排空阶段改用进程级信号：对端的 stop 已经消费过，
    // 若继续用它，match_out 满时会把还没处理完的事件当成"停机丢弃"。
    void set_stop(StopToken stop) noexcept {
        stop_ = stop;
    }

    template <class Init>
    void emit(Init&& init) noexcept {
        if (cur_ == end_ && !refill()) {
            ++dropped_;
            return;
        }
        init(*cur_);
        ++cur_;
    }

    // 提交本批已写入的事件（一次 release）。一批命令处理完后调用；
    // 若要更低延时可改为每条命令后调用（代价是每条命令一次 release 写）。
    //
    // 不变式：begin_ != nullptr 蕴含本批至少写入了 1 条事件（refill 只在 emit 里
    // 发生，且紧接着就写一条）。zrqueue 没有"取消预留"的接口，空预留再提交会让
    // Debug 构建的 pending_claim_ 断言失败。
    void flush() noexcept {
        if (begin_ == nullptr) {
            return;
        }
        const std::size_t used = static_cast<std::size_t>(cur_ - begin_);
        if (used != 0) {
            ring_.commit(used);
        }
        begin_ = nullptr;
        cur_   = nullptr;
        end_   = nullptr;
    }

    // 环满导致的自旋次数（正常应接近 0）。
    std::uint64_t stalls() const noexcept {
        return stalls_;
    }
    // 停机期间被迫丢弃的事件数（正常应恒为 0）。
    std::uint64_t dropped() const noexcept {
        return dropped_;
    }

private:
    static constexpr std::size_t kBatch = 64;

    // 提交上一批并预留新的一批。环满时自旋；收到停机信号则放弃并返回 false。
    bool refill() noexcept {
        flush();
        for (;;) {
            std::size_t granted = 0;
            begin_ = ring_.alloc_bulk(kBatch, granted);
            if (begin_ != nullptr) {
                cur_ = begin_;
                end_ = begin_ + granted;
                return true;
            }
            if (stop_.stop()) {
                begin_ = nullptr;
                cur_   = nullptr;
                end_   = nullptr;
                return false;
            }
            ++stalls_;
            Spin::hint();
        }
    }

    Ring&       ring_;
    StopToken   stop_;
    ExecutionReport*      begin_  = nullptr;  // 本批预留段的起点
    ExecutionReport*      cur_    = nullptr;  // 下一个可写槽
    ExecutionReport*      end_    = nullptr;  // 本批预留段的终点
    std::uint64_t stalls_  = 0;
    std::uint64_t dropped_ = 0;
};

}  // namespace zrm
