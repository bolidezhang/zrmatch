#pragma once

// 事件输出抽象。撮合内核只依赖 ReportSink 这五个 noexcept 方法，
// 不关心事件写到哪里：RingSink 写 match_out 环，BufferSink 写调用方缓冲。

#include <concepts>
#include <cstddef>
#include <cstdint>

#include "zrm/messages.hpp"
#include "zrm/order_pool.hpp"
#include "zrm/types.hpp"

namespace zrm {

template <class S>
concept ReportSink = requires(S& s, const OrderRequest& c, const OrderNode& m, price_t px, qty_t q,
                             reason_t reason, OrderState st, trade_id_t trade_id) {
    { s.fill(c, m, px, q, trade_id) } -> std::same_as<void>;
    { s.accept(c, q, st) }           -> std::same_as<void>;
    { s.reject(c, reason) }          -> std::same_as<void>;
    { s.canceled(c, px, q, reason) } -> std::same_as<void>;
    { s.cancel_rejected(c, reason) } -> std::same_as<void>;
};

struct SinkCounters {
    std::uint64_t events   = 0;
    std::uint64_t fills    = 0;
    std::uint64_t rejected = 0;
};

// CRTP 基类：五个事件方法只写一次，派生类只需提供 emit(ExecutionReport&) 的写入方式。
// 计数器是普通整数，只在撮合线程写。
template <class Derived>
class ReportSinkBase {
public:
    const SinkCounters& counters() const noexcept {
        return counters_;
    }

    // 一笔成交：taker = c，maker = m，成交价取 maker 挂单价。
    // order_user 由 emit_event 从 c.user_id 写入；此处补 maker 的订单号与席位。
    // 结算需要双方身份：maker 成交后已从簿中删除，下游无法反查。
    void fill(const OrderRequest& c, const OrderNode& m, price_t px, qty_t q,
              trade_id_t trade_id) noexcept {
        emit_event(ReportKind::Fill, c, [&](ExecutionReport& e) noexcept {
            e.trade_id   = trade_id;
            e.maker_id   = m.order_id;
            e.maker_user = m.user_id;
            e.price      = px;
            e.qty        = q;
        });
        ++counters_.fills;
    }

    // 订单被接受：remaining 为成交后的剩余量，st 为成交后状态。
    void accept(const OrderRequest& c, qty_t remaining, OrderState st) noexcept {
        emit_event(ReportKind::Accepted, c, [&](ExecutionReport& e) noexcept {
            e.qty   = remaining;
            e.state = static_cast<std::uint8_t>(st);
        });
    }

    void reject(const OrderRequest& c, reason_t reason) noexcept {
        emit_event(ReportKind::Rejected, c, [&](ExecutionReport& e) noexcept {
            e.reason = reason;
            e.state  = static_cast<std::uint8_t>(OrderState::Rejected);
        });
        ++counters_.rejected;
    }

    // 撤单成功或余量撤销。
    void canceled(const OrderRequest& c, price_t px, qty_t q, reason_t reason) noexcept {
        emit_event(ReportKind::Canceled, c, [&](ExecutionReport& e) noexcept {
            e.price  = px;
            e.qty    = q;
            e.reason = reason;
            e.state  = static_cast<std::uint8_t>(OrderState::Canceled);
        });
    }

    void cancel_rejected(const OrderRequest& c, reason_t reason) noexcept {
        emit_event(ReportKind::CancelRejected, c, [&](ExecutionReport& e) noexcept {
            e.reason = reason;
        });
        ++counters_.rejected;
    }

protected:
    ReportSinkBase() = default;

private:
    Derived& self() noexcept {
        return static_cast<Derived&>(*this);
    }

    template <class Init>
    void emit_event(ReportKind kind, const OrderRequest& c, Init&& init) noexcept {
        self().emit([&](ExecutionReport& e) noexcept {
            e.trade_id   = trade_id_t{};
            e.order_id   = c.order_id;
            e.order_user = c.user_id;
            e.maker_id   = 0;
            e.price      = c.price;
            e.qty        = 0;
            e.reason     = kReasonNone;
            e.maker_user = 0;
            e.kind       = static_cast<std::uint8_t>(kind);
            e.side       = c.side;
            e.state      = static_cast<std::uint8_t>(OrderState::New);
            // 入环时间：截取请求 ts_in（网关打点）的低 32 位，内核不读时钟。
            // 注意这是委托到达时刻，不是撮合时刻。
            e.ts_in      = static_cast<std::uint32_t>(c.ts_in);
            init(e);
        });
        ++counters_.events;
    }

    SinkCounters counters_;
};

// 写调用方提供的缓冲，缓冲满后只计数不写。测试与基准用。
class BufferSink : public ReportSinkBase<BufferSink> {
public:
    BufferSink(ExecutionReport* buf, std::size_t cap) noexcept : buf_(buf), cap_(cap) {}

    template <class Init>
    void emit(Init&& init) noexcept {
        if (count_ < cap_) {
            init(buf_[count_]);
        }
        ++count_;
    }

    void clear() noexcept {
        count_ = 0;
    }
    std::size_t count() const noexcept {
        return count_;
    }

private:
    ExecutionReport *buf_;
    std::size_t cap_;
    std::size_t count_ = 0;
};

}  // namespace zrm
