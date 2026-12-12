#pragma once

// 撮合内核的输入请求与输出回报。
// 两者都是 64B（一条缓存行），经 zrqueue 环传递：生产者/消费者各一次缓存行迁移
// 即可取走整条消息。环与消息只含定长字段，不含指针。
//
// 命名沿用 FIX 术语：OrderRequest 涵盖新单与撤单；ExecutionReport 是
// 接受 / 拒绝 / 成交 / 撤销的标准叫法。

#include <cstddef>
#include <cstdint>

#include "zrm/types.hpp"

namespace zrm {

// 网关/定序进程 → 分片（match_in）。
//
// 字段按宽度分组（8B → 4B → 1B），保证结构体内部零填充：
//
//   0  seq          8
//   8  order_id     8
//  16  price        8
//  24  qty          8
//  32  ts_in        8
//  40  reserved     8   （预留；定为 8B 是为了补满，不留尾部空洞）
//  48  symbol       4
//  52  user_id      4
//  56  client_id    4
//  60  op side type flags  4×1
//  64
struct alignas(kCacheLine) OrderRequest {
    // ---- 8 字节字段 ----
    seq_t      seq      = 0;  // 到达序号（定序点赋值，单调递增）
    order_id_t order_id = 0;  // 新单：订单号；撤单：被撤订单号
    price_t    price    = 0;  // 限价 / 保护价；市价单为 0
    qty_t      qty      = 0;  // 新单数量；撤单忽略
    std::uint64_t ts_in = 0;  // 入环时间戳；只透传，不参与撮合
    std::uint64_t reserved = 0;  // 预留

    // ---- 4 字节字段 ----
    symbol_t      symbol    = 0;  // 稠密产品下标
    user_t        user_id   = 0;  // 下单席位
    std::uint32_t client_id = 0;  // 会话/通道（当前未使用，预留）

    // ---- 1 字节字段 ----
    std::uint8_t op    = 0;  // RequestKind
    std::uint8_t side  = 0;  // Side
    std::uint8_t type  = 0;  // OrderType
    std::uint8_t flags = 0;  // 预留
};
static_assert(sizeof(OrderRequest) == kCacheLine, "OrderRequest must be one cache line");
// 锁定布局：任何字段改动导致填充时这里会报错。
static_assert(offsetof(OrderRequest, seq) == 0);
static_assert(offsetof(OrderRequest, order_id) == 8);
static_assert(offsetof(OrderRequest, price) == 16);
static_assert(offsetof(OrderRequest, qty) == 24);
static_assert(offsetof(OrderRequest, ts_in) == 32);
static_assert(offsetof(OrderRequest, reserved) == 40);
static_assert(offsetof(OrderRequest, symbol) == 48);
static_assert(offsetof(OrderRequest, user_id) == 52);
static_assert(offsetof(OrderRequest, client_id) == 56);
static_assert(offsetof(OrderRequest, op) == 60);
static_assert(offsetof(OrderRequest, side) == 61);
static_assert(offsetof(OrderRequest, type) == 62);
static_assert(offsetof(OrderRequest, flags) == 63);

// 分片 → 发布进程（match_out）。
//
// 字段复用：price / qty / state 的含义随 kind 变化（见各字段注释）。
//
// 成交要同时给出双方身份：taker 是 order_id + order_user，maker 是
// maker_id + maker_user。两者都必须在事件里给出：
//   - maker 成交后已从簿中删除，下游无法反查；
//   - taker 的订单可能还挂着，但下游若淘汰了订单记录就查不到；
//   - 只有撮合引擎知道"哪笔 maker 成交给了哪笔 taker"。
// 只给 maker 而不给 taker 会造成不对称，结算必须靠网关做关联，多一条失效路径。
//
// 仍是 64B（一条缓存行）。trade_id 从 8B 扩到 16B 后，靠以下调整抵消：
//   - symbol 并入 trade_id.symbol（下游从 trade_id 取）；
//   - reason 4B → 1B（原因码只有 13 个）；
//   - 去掉从未被读的 flags；
//   - ts_in 从 8B 缩到 4B（只保留低 32 位）；
//   - 新增 order_user 4B。
//
//    0  trade_id.seq      8
//    8  trade_id.epoch    4
//   12  trade_id.symbol   4
//   16  order_id          8     
//   24  maker_id          8
//   32  price             8     
//   40  qty               8
//   48  order_user        4     
//   52  maker_user        4
//   56  reason            1     
//   57  kind              1
//   58  side              1     
//   59  state             1
//   60  ts_in             4   ← 入环时间的 TSC 低 32 位
//   64
struct alignas(kCacheLine) ExecutionReport {
    // ---- 16 字节：128 位组合键，内部零填充 ----
    trade_id_t trade_id{};       // Fill：symbol|epoch|seq；其余 kind 为全 0

    // ---- 8 字节字段 ----
    order_id_t order_id    = 0;  // taker / 被操作订单
    order_id_t maker_id    = 0;  // Fill 的对手订单号，否则 0
    price_t    price       = 0;  // 成交价（maker 挂单价）/ 订单价
    qty_t      qty         = 0;  // Fill 成交量 / Canceled 撤销量 / Accepted 剩余量

    // ---- 4 字节字段 ----
    user_t order_user = 0;       // taker 席位（来自请求的 user_id）
    user_t maker_user = 0;       // Fill 的对手席位；其余 kind 为 0

    // ---- 1 字节字段 ----
    reason_t     reason = kReasonNone;  // Rejected / Canceled / CancelRejected 的原因码
    std::uint8_t kind   = 0;  // ReportKind
    std::uint8_t side   = 0;  // taker 方向
    std::uint8_t state  = 0;  // OrderState（Accepted 时为成交后状态）

    // ---- 委托入环时间：TSC 原始计数的低 32 位 ----
    //
    // 取自请求的 OrderRequest::ts_in（网关在入环前打点），撮合只做截断，
    // 不读时钟。它是"委托到达"的时刻，不是撮合开始/结束的时刻；
    // 同一请求产生的多个回报共享这一个值。
    //
    // 只留 4 字节是因为其余字段排完恰好剩 4 字节。完整值由消费端还原：
    //     ts = TscClock::reconstruct(ts_in, TscClock::now())
    // 低 32 位每 2^32 个计数回绕一次，还原必须在 2^31 个计数内完成。
    // 换算成墙钟取决于本机 TSC 频率（3GHz 时约 0.7 秒），因此只适合在线消费。
    std::uint32_t ts_in = 0;
};
static_assert(sizeof(ExecutionReport) == kCacheLine, "ExecutionReport must be one cache line");
static_assert(alignof(ExecutionReport) == kCacheLine);
static_assert(sizeof(trade_id_t) == 16, "trade_id_t must stay 16 bytes");
// 偏移量锁定：任何字段改动导致填充时编译失败。
static_assert(offsetof(ExecutionReport, trade_id) == 0);
static_assert(offsetof(ExecutionReport, order_id) == 16);
static_assert(offsetof(ExecutionReport, maker_id) == 24);
static_assert(offsetof(ExecutionReport, price) == 32);
static_assert(offsetof(ExecutionReport, qty) == 40);
static_assert(offsetof(ExecutionReport, order_user) == 48);
static_assert(offsetof(ExecutionReport, maker_user) == 52);
static_assert(offsetof(ExecutionReport, reason) == 56);
static_assert(offsetof(ExecutionReport, kind) == 57);
static_assert(offsetof(ExecutionReport, side) == 58);
static_assert(offsetof(ExecutionReport, state) == 59);
static_assert(offsetof(ExecutionReport, ts_in) == 60);

}  // namespace zrm
