#pragma once

// 朴素参考模型：std::map<价格, std::deque<订单>>，每步全量重算最优档。
// 慢但显然正确，供差分测试逐步比对。

#include <cstdint>
#include <deque>
#include <initializer_list>
#include <map>
#include <utility>
#include <vector>

#include "zrm/config.hpp"
#include "zrm/messages.hpp"
#include "zrm/types.hpp"

namespace zrmref {

struct ROrder {
    zrm::order_id_t id    = 0;
    zrm::user_t     user  = 0;
    zrm::qty_t      qty   = 0;
    std::uint64_t   added = 0;  // 入簿顺序
};

struct RFill {
    zrm::order_id_t taker = 0;
    zrm::order_id_t maker = 0;
    zrm::user_t     maker_user = 0;
    zrm::price_t    price = 0;
    zrm::qty_t      qty   = 0;
};

struct REvent {
    zrm::ReportKind     kind   = zrm::ReportKind::Rejected;
    zrm::order_id_t id     = 0;
    zrm::order_id_t maker  = 0;
    zrm::price_t    price  = 0;
    zrm::qty_t      qty    = 0;
    std::uint32_t   reason = 0;
};

// 单产品参考簿。不做入参校验（调用方保证命令合法），不做订单池容量限制。
class ReferenceBook {
public:
    ReferenceBook(zrm::price_t base, zrm::price_t tick, std::uint32_t nticks)
        : base_(base), tick_(tick), nticks_(nticks) {}

    std::vector<REvent> on_new(const zrm::OrderRequest& c) {
        std::vector<REvent> ev;
        const zrm::Side taker = static_cast<zrm::Side>(c.side);
        const zrm::OrderType type = static_cast<zrm::OrderType>(c.type);
        const bool buy = (taker == zrm::Side::Buy);
        auto& opp = buy ? asks_ : bids_;

        zrm::qty_t remaining = c.qty;
        while (remaining > 0 && !opp.empty()) {
            auto it = buy ? opp.begin() : std::prev(opp.end());
            const zrm::price_t px = it->first;
            if (type != zrm::OrderType::Market &&
                !(buy ? px <= c.price : px >= c.price)) {
                break;
            }
            auto& q = it->second;
            while (remaining > 0 && !q.empty()) {
                ROrder& m = q.front();
                const zrm::qty_t fill = m.qty < remaining ? m.qty : remaining;
                ev.push_back(REvent{zrm::ReportKind::Fill, c.order_id, m.id, px, fill, 0});
                remaining -= fill;
                if (fill == m.qty) {
                    q.pop_front();
                } else {
                    m.qty -= fill;
                }
            }
            if (q.empty()) {
                opp.erase(it);
            }
        }

        if (remaining == 0) {
            ev.push_back(REvent{zrm::ReportKind::Accepted, c.order_id, 0, c.price, 0, 0});
            return ev;
        }
        if (type == zrm::OrderType::Market) {
            if (remaining == c.qty) {  // 零成交：拒单
                ev.push_back(REvent{zrm::ReportKind::Rejected, c.order_id, 0, 0, 0,
                                    zrm::kReasonNoLiquidity});
            } else {  // 有成交：余量撤销
                ev.push_back(REvent{zrm::ReportKind::Canceled, c.order_id, 0, 0, remaining,
                                    zrm::kReasonMarketRemainder});
            }
            return ev;
        }
        auto& own = buy ? bids_ : asks_;
        own[c.price].push_back(ROrder{c.order_id, c.user_id, remaining, ++counter_});
        ev.push_back(REvent{zrm::ReportKind::Accepted, c.order_id, 0, c.price, remaining, 0});
        return ev;
    }

    // 撤单。返回 false 表示订单不存在。
    bool on_cancel(zrm::order_id_t id, zrm::price_t* px, zrm::qty_t* qty) {
        for (auto* book : {&bids_, &asks_}) {
            for (auto it = book->begin(); it != book->end(); ++it) {
                auto& q = it->second;
                for (auto qi = q.begin(); qi != q.end(); ++qi) {
                    if (qi->id != id) {
                        continue;
                    }
                    *px = it->first;
                    *qty = qi->qty;
                    q.erase(qi);
                    if (q.empty()) {
                        book->erase(it);
                    }
                    return true;
                }
            }
        }
        return false;
    }

    // 簿的规范化描述：各档价格与总量（按价格升序），供终态比对。
    std::vector<std::pair<zrm::price_t, zrm::qty_t>> snapshot() const {
        std::vector<std::pair<zrm::price_t, zrm::qty_t>> out;
        for (const auto& kv : bids_) {
            zrm::qty_t total = 0;
            for (const ROrder& o : kv.second) {
                total += o.qty;
            }
            out.emplace_back(kv.first, total);
        }
        for (const auto& kv : asks_) {
            zrm::qty_t total = 0;
            for (const ROrder& o : kv.second) {
                total += o.qty;
            }
            out.emplace_back(kv.first, total);
        }
        return out;
    }

    zrm::qty_t total_bid() const {
        zrm::qty_t t = 0;
        for (const auto& kv : bids_) {
            for (const ROrder& o : kv.second) {
                t += o.qty;
            }
        }
        return t;
    }
    zrm::qty_t total_ask() const {
        zrm::qty_t t = 0;
        for (const auto& kv : asks_) {
            for (const ROrder& o : kv.second) {
                t += o.qty;
            }
        }
        return t;
    }

private:
    zrm::price_t    base_;
    zrm::price_t    tick_;
    std::uint32_t   nticks_;
    std::uint64_t   counter_ = 0;
    std::map<zrm::price_t, std::deque<ROrder>> bids_;
    std::map<zrm::price_t, std::deque<ROrder>> asks_;
};

}  // namespace zrmref
