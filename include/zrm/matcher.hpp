#pragma once

// 单产品撮合核心。状态只有簿、订单池、订单号索引三个引用；热路径零分配、零锁、
// 零系统调用、全程 noexcept。不读时钟：时间戳由生产端打点并透传到事件。
//
// 撮合原则：
//   价格优先 —— 总是先吃最优价档（买方取最低卖价，卖方取最高买价）。
//   时间优先 —— 同价档内按 FIFO，头部为最早订单。
//   成交价   —— 取 maker 挂单价。
//
// 订单类型：
//   Limit           按限价撮合，余量挂簿。
//   Market          吃对手盘直到成交或对手盘空，余量撤销；零成交则拒单。
//   MarketProtected 只在保护价内撮合，余量以保护价挂簿。

#include <cstdint>

#include "zrm/book.hpp"
#include "zrm/messages.hpp"
#include "zrm/order_index.hpp"
#include "zrm/order_pool.hpp"
#include "zrm/probe.hpp"
#include "zrm/sink.hpp"
#include "zrm/types.hpp"

namespace zrm {

// Probe：阶段探针（默认 NoProbe，编译期消除、零开销）。基准注入计时探针
// 把 process() 按阶段计时，见 include/zrm/probe.hpp。
template <class Ladder, class Pool, class Index, class Probe = NoProbe>
class Matcher {
public:
    // 冷路径：绑定共享的池与索引，以及本产品的簿。
    // 同时缓存池/索引的热路径视图（裸指针 + 计数指针），热路径不再经 pool_/index_
    // 二次加载。
    void init(SymbolBook<Ladder>* book, Pool* pool, Index* index) noexcept {
        book_        = book;
        pool_        = pool;
        index_       = index;
        pool_view_   = pool->view();
        index_view_  = index->view();
    }

    // 处理一条命令，事件经 sink 写出。
    template <ReportSink Sink>
    void on_command(const OrderRequest& c, Sink& sink) noexcept {
        if (c.op == static_cast<std::uint8_t>(RequestKind::NewOrder)) {
            handle_new(c, sink);
            return;
        }
        if (c.op == static_cast<std::uint8_t>(RequestKind::CancelOrder)) {
            handle_cancel(c, sink);
            return;
        }
        sink.reject(c, kReasonBadCmd);
    }

private:
    template <ReportSink Sink>
    void handle_new(const OrderRequest& c, Sink& sink) noexcept {
        // 限价 / 保护价单：validate 同时算出价格档下标，挂簿路径直接复用，不重复换算。
        // 两条梯的 base / tick / nticks 相同，下标与方向无关。
        std::int32_t li = -1;
        {
            ProbeScope<Probe> ps(Stage::Validate);
            if (!validate(c, sink, li)) {
                return;
            }
        }

        const Side taker = static_cast<Side>(c.side);
        const bool unlimited = (c.type == static_cast<std::uint8_t>(OrderType::Market));
        Ladder& opp = book_->ladder(opposite(taker));
        qty_t remaining = c.qty;

        {
            ProbeScope<Probe> ps(Stage::Match);
            while (remaining > 0 && !opp.empty()) {
                const std::int32_t bi = opp.best_index();
                const price_t maker_px = opp.price_at(bi);
                if (!unlimited && !crosses(taker, maker_px, c.price)) {
                    break;
                }
                Level& lv = opp.level(bi);
                while (remaining > 0 && lv.head != kNoSlot) {
                    const slot_t hs = lv.head;
                    OrderNode& m = pool_view_.at(hs);
                    const qty_t fill = (m.qty < remaining) ? m.qty : remaining;
                    sink.fill(c, m, maker_px, fill,
                              make_trade_id(book_->symbol(), book_->epoch(),
                                            book_->next_trade_seq()));
                    remaining -= fill;
                    if (fill == m.qty) {  // maker 全部成交，移出簿
                        opp.unlink(bi, hs, pool_view_);
                        index_view_.erase(m.order_id);
                        pool_view_.free(hs);
                    } else {  // maker 部分成交，留在档首
                        opp.reduce_head(bi, hs, fill, pool_view_);
                    }
                }
            }

            if (remaining == 0) {
                sink.accept(c, 0, OrderState::Filled);
                return;
            }

            if (unlimited) {
                // 市价单余量撤销：零成交则拒单，有成交则回报余量撤销。
                if (remaining == c.qty) {
                    sink.reject(c, kReasonNoLiquidity);
                } else {
                    sink.canceled(c, 0, remaining, kReasonMarketRemainder);
                }
                return;
            }
        }

        {
            ProbeScope<Probe> ps(Stage::Rest);
            // Limit / MarketProtected：余量以 c.price 挂簿。li 由 validate 算出（已确认 >= 0）。
            const slot_t s = pool_view_.alloc();
            if (s == kNoSlot) {
                sink.reject(c, kReasonBookFull);
                return;
            }
            OrderNode& o = pool_view_.at(s);
            o.order_id = c.order_id;
            o.user_id  = c.user_id;
            o.price    = c.price;
            o.qty      = remaining;
            o.symbol   = c.symbol;
            o.type     = c.type;
            book_->ladder(taker).append(li, s, remaining, pool_view_);
            if (!index_view_.insert(c.order_id, s)) {  // 索引容量 ≥ 2 × 池容量，正常不会失败
                book_->ladder(taker).unlink(li, s, pool_view_);
                pool_view_.free(s);
                sink.reject(c, kReasonBookFull);
                return;
            }

            const OrderState st =
                (remaining == c.qty) ? OrderState::New : OrderState::PartiallyFilled;
            sink.accept(c, remaining, st);
        }
    }

    template <ReportSink Sink>
    void handle_cancel(const OrderRequest& c, Sink& sink) noexcept {
        ProbeScope<Probe> ps(Stage::Cancel);
        const slot_t s = index_view_.find(c.order_id);
        if (s == kNoSlot) {
            sink.cancel_rejected(c, kReasonUnknownOrder);
            return;
        }
        const OrderNode& o = pool_view_.at(s);
        if (o.symbol != c.symbol) {  // 订单不在该产品下
            sink.cancel_rejected(c, kReasonUnknownOrder);
            return;
        }
        const price_t px = o.price;
        const qty_t remaining = o.qty;
        book_->ladder(o.side()).unlink(static_cast<std::int32_t>(o.level_idx()), s, pool_view_);
        index_view_.erase(c.order_id);
        pool_view_.free(s);
        sink.canceled(c, px, remaining, kReasonNone);
    }

    // 校验新单。通过时 li 给出 c.price 的档下标（限价 / 保护价单），市价单保持 -1。
    // 价格→档下标只在这里换算一次：挂簿路径复用 li，避免重复的除法。
    template <ReportSink Sink>
    bool validate(const OrderRequest& c, Sink& sink, std::int32_t& li) noexcept {
        li = -1;
        if (c.order_id == 0) {
            sink.reject(c, kReasonBadOrderId);
            return false;
        }
        if (index_view_.find(c.order_id) != kNoSlot) {
            sink.reject(c, kReasonDupOrderId);
            return false;
        }
        if (c.side > static_cast<std::uint8_t>(Side::Sell)) {
            sink.reject(c, kReasonBadSide);
            return false;
        }
        if (c.type > static_cast<std::uint8_t>(OrderType::MarketProtected)) {
            sink.reject(c, kReasonBadType);
            return false;
        }
        if (c.qty <= 0) {
            sink.reject(c, kReasonBadQty);
            return false;
        }
        if (c.type != static_cast<std::uint8_t>(OrderType::Market)) {
            const std::int32_t idx = book_->ladder(Side::Buy).index_of(c.price);
            if (c.price <= 0 || idx < 0) {
                sink.reject(c, kReasonBadPrice);
                return false;
            }
            li = idx;
        }
        return true;
    }

    // 买方：maker 价 <= 上限；卖方：maker 价 >= 下限。
    static bool crosses(Side taker, price_t maker_px, price_t limit) noexcept {
        return taker == Side::Buy ? maker_px <= limit : maker_px >= limit;
    }

    // 以下均为非拥有指针，由 Shard 持有并保证生命周期；init() 时绑定。
    SymbolBook<Ladder>* book_  = nullptr;  // 本产品订单簿（买 / 卖两个 DenseLadder）
    Pool*               pool_  = nullptr;  // 分片共享的订单池（槽位分配 / 回收）
    Index*              index_ = nullptr;  // 分片共享的订单号 → 槽位索引（查重 / 挂单 / 撤单）
    // 池 / 索引的热路径视图（init() 时缓存；热路径只读它们，不经 pool_/index_ 二次加载）。
    typename Pool::View  pool_view_{};
    typename Index::View index_view_{};
};

}  // namespace zrm
