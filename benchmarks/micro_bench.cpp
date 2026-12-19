// 归因微基准：把内核热路径的每个原语单独拿出来测，并对比"小工作集"与"生产工作集"。
//
// 为什么需要它：硬件计数器（perf stat / ETW PMC）在目标机器上未必可用
// （Windows 的 wpr -start 需要管理员；Linux VM 不一定透传 PMU）。本基准不依赖任何
// 权限，靠"隔离实验"回答两个问题：
//
//   1. 每条命令的时间花在哪？   —— 逐个原语计时（查重探测 / 池分配 / 事件写 / 簿定位 / 整条 process）
//   2. 缓存缺失占多少？         —— 同一段代码在小工作集（进 L1/L2）与生产工作集下分别跑，
//                                  两者之差即"内存墙"的代价，也是 A1/A3/A5 的收益上限。
//
// 用法：
//   zrm_micro [--cpu N] [--samples N] [--reps R] [--products N] [--ticks N]
//
// 所有数字都是本机实测（序列化 rdtsc，已扣除空测开销），不是估算。

#include <algorithm>
#include <bit>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "zrm/affinity.hpp"
#include "zrm/config.hpp"
#include "zrm/cpu.hpp"
#include "zrm/demo_gen.hpp"
#include "zrm/messages.hpp"
#include "zrm/order_index.hpp"
#include "zrm/order_pool.hpp"
#include "zrm/price_ladder.hpp"
#include "zrm/shard.hpp"
#include "zrm/sink.hpp"
#include "zrm/types.hpp"

#include "bench_tsc.hpp"

using namespace zrm;

namespace {

using zrm::bench::measure_timer_overhead;
using zrm::bench::tsc_begin;
using zrm::bench::tsc_end;

struct Options {
    std::uint64_t samples  = 1000000;
    std::uint32_t products = 1000;
    std::uint32_t ticks    = 2048;
    std::uint64_t seed     = 1;
    int           reps     = 5;
    int           cpu      = -1;
    bool          serialized = true;
};

// 事件缓冲容量：单条命令最多产生几十个事件，65536 足够任何一次 emit 不溢出。
constexpr std::size_t kEventBufLocal = 65536;

bool parse_u64(const char* s, std::uint64_t& out) {
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s, &end, 10);
    if (end == s || *end != '\0') {
        return false;
    }
    out = static_cast<std::uint64_t>(v);
    return true;
}

struct Stat {
    double min  = 0;
    double p50  = 0;
    double p90  = 0;
    double p99  = 0;
    double max  = 0;
    double mean = 0;
};

// 逐条计时的结果：已排序的 tick 数组转纳秒统计。
// 传入的数组必须是**未扣除**开销的原始 tick（各实验函数只记录原始差值），
// 扣除只在这里做一次——重复扣除会系统性低估。
Stat stats_of(std::vector<std::uint64_t>& v, std::uint64_t overhead) {
    for (std::uint64_t& x : v) {
        x = x > overhead ? x - overhead : 0;
    }
    std::sort(v.begin(), v.end());
    const double ns = TscClock::ns_per_tick();
    const std::size_t n = v.size();
    auto at = [&](double pct) {
        const std::size_t idx = static_cast<std::size_t>(pct / 100.0 * static_cast<double>(n - 1));
        return static_cast<double>(v[idx]) * ns;
    };
    Stat s;
    s.min = static_cast<double>(v.front()) * ns;
    s.p50 = at(50.0);
    s.p90 = at(90.0);
    s.p99 = at(99.0);
    s.max = static_cast<double>(v.back()) * ns;
    double sum = 0.0;
    for (const std::uint64_t x : v) {
        sum += static_cast<double>(x);
    }
    s.mean = n != 0 ? sum / static_cast<double>(n) * ns : 0.0;
    return s;
}

ShardConfig make_config(std::uint32_t products, std::uint32_t ticks) {
    ShardConfig cfg;
    cfg.shard_id = 0;
    for (std::uint32_t i = 0; i < products; ++i) {
        SymbolConfig s;
        s.id         = i;
        s.base_price = 10000;
        s.tick_size  = 1;
        s.num_ticks  = ticks;
        cfg.symbols.push_back(s);
    }
    return cfg;
}

void print_row(const char* name, const Stat& s, const char* note) {
    std::printf("  %-34s min=%6.1f p50=%6.1f p90=%6.1f p99=%7.1f mean=%6.1f  %s\n",
                name, s.min, s.p50, s.p90, s.p99, s.mean, note);
}

// ---------------------------------------------------------------- 原语隔离实验
//
// 每个实验只测一个原语，命令流与基准相同，但不走完整的 Shard::process。

// 查重探测：新单在索引里查一次（每条命令必做，70–90% 的命令）。
//
// 表必须先填充到真实占用率再探测：空表上 find 总是第一次比较就命中空槽，
// 测不到冲突链。两种尺寸用**相同负载因子**，这样探测链长度可比，差值只反映
// 表的大小（缓存缺失），不混入负载差异。
//
// 索引放堆上：OrderIndex<2^19> 是 8 MiB 的 std::array，放栈上会溢出。
//
// 填充用的订单号取自 2^40 以上的区间，与被探测的订单号不相交——
// 探测的都是"一定不存在"的号，对应新单查重的真实路径。
constexpr order_id_t kPopulateBase = std::uint64_t{1} << 40;

template <class Index>
Stat probe_populated_index(std::size_t populate, const std::vector<order_id_t>& ids,
                           bool serialized, std::uint64_t overhead,
                           std::vector<std::uint64_t>& lat) {
    const auto idx = std::make_unique<Index>();
    for (std::size_t i = 0; i < populate; ++i) {
        idx->insert(kPopulateBase + i, static_cast<slot_t>(i));
    }
    lat.resize(ids.size());
    volatile slot_t sink = 0;  // 防止整个查找被优化掉
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const std::uint64_t a = tsc_begin(serialized);
        const slot_t s = idx->find(ids[i]);
        const std::uint64_t b = tsc_end(serialized);
        sink = sink + s;
        lat[i] = b - a;
    }
    (void)sink;
    return stats_of(lat, overhead);
}

// 跑完整命令流，记录池的峰值占用（最小空闲槽数）。
// A3 要把池/索引容量调小，必须先知道真实负载需要多少槽位——容量定小了会
// 触发 kReasonBookFull，定大了就白占内存、拖慢索引探测（见 A1 容量扫描）。
template <class ShardT>
std::uint32_t peak_pool_usage(const ShardConfig& cfg, const std::vector<OrderRequest>& warm,
                              const std::vector<OrderRequest>& cmds,
                              std::uint64_t* book_full_out = nullptr) {
    ShardT shard(cfg);
    std::vector<ExecutionReport> buf(kEventBufLocal);
    BufferSink sink(buf.data(), buf.size());
    const std::uint32_t cap = shard.pool().capacity();
    std::uint32_t min_free = cap;
    std::uint64_t book_full = 0;
    auto feed = [&](const std::vector<OrderRequest>& v) {
        for (const OrderRequest& c : v) {
            shard.process(c, sink);
            for (std::size_t i = 0; i < sink.count() && i < buf.size(); ++i) {
                if (buf[i].reason == kReasonBookFull) {
                    ++book_full;
                }
            }
            sink.clear();
            min_free = std::min(min_free, shard.pool().free_count());
        }
    };
    feed(warm);
    feed(cmds);
    if (book_full_out != nullptr) {
        *book_full_out = book_full;
    }
    return cap - min_free;  // 峰值占用槽数
}

// 建一个预热过的分片：全新状态 + 跑完 warm 流。
// 每轮都必须重建——复用同一个分片会让第二轮起的订单号全部变成"重单"，
// 走最短的拒单路径，测出来的就不是真实撮合了（这正是本基准最初的 bug）。
template <class ShardT>
std::unique_ptr<ShardT> make_warmed_shard(const ShardConfig& cfg,
                                          const std::vector<OrderRequest>& warm) {
    auto s = std::make_unique<ShardT>(cfg);
    std::vector<ExecutionReport> buf(kEventBufLocal);
    BufferSink sink(buf.data(), buf.size());
    for (const OrderRequest& c : warm) {
        s->process(c, sink);
        sink.clear();
    }
    return s;
}

// 池分配 + 释放：LIFO 空闲栈的两次访存。
// 分配出的节点不写内容（只测寻址），立刻归还，所以池占用恒为 0。
template <class Pool>
Stat pool_alloc_free(Pool& pool, std::size_t n, bool serialized, std::uint64_t overhead,
                     std::vector<std::uint64_t>& lat) {
    lat.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t a = tsc_begin(serialized);
        const slot_t s = pool.alloc();
        pool.free(s);
        const std::uint64_t b = tsc_end(serialized);
        lat[i] = b - a;
    }
    return stats_of(lat, overhead);
}

// 事件写：把一条命令渲染成一个 64B 回报（emit_event 的全部字段写入）。
// 写入的是调用方缓冲，测的是纯写成本，不含环。
Stat emit_only(const std::vector<OrderRequest>& cmds, bool serialized, std::uint64_t overhead,
               std::vector<std::uint64_t>& lat) {
    std::vector<ExecutionReport> buf(kEventBufLocal);
    BufferSink sink(buf.data(), buf.size());
    lat.resize(cmds.size());
    for (std::size_t i = 0; i < cmds.size(); ++i) {
        const std::uint64_t a = tsc_begin(serialized);
        sink.accept(cmds[i], cmds[i].qty, OrderState::New);
        const std::uint64_t b = tsc_end(serialized);
        sink.clear();
        lat[i] = b - a;
    }
    return stats_of(lat, overhead);
}

// 簿定位：按 symbol 找到簿头，再取对手梯的最优档下标与档位（不做撮合）。
// 只读不写，测的是 docs/03 §7 那条"簿头 → 档位 → 节点"依赖链的前两跳。
template <class ShardT>
Stat locate_book(ShardT& shard, const std::vector<OrderRequest>& cmds, bool serialized,
                 std::uint64_t overhead, std::vector<std::uint64_t>& lat) {
    lat.resize(cmds.size());
    volatile std::int64_t sink = 0;
    for (std::size_t i = 0; i < cmds.size(); ++i) {
        const OrderRequest& c = cmds[i];
        const std::uint64_t a = tsc_begin(serialized);
        const typename ShardT::Book* b = shard.book(c.symbol);
        std::int64_t acc = 0;
        if (b != nullptr) {
            const Side opp = opposite(static_cast<Side>(c.side));
            const auto& lad = b->ladder(opp);
            acc += lad.best_index();
            if (lad.best_index() >= 0) {
                acc += lad.level(lad.best_index()).total;
            }
        }
        const std::uint64_t e = tsc_end(serialized);
        sink = sink + acc;
        lat[i] = e - a;
    }
    (void)sink;
    return stats_of(lat, overhead);
}

// 整条 process（对照组）：与 zrm_bench 的逐条计时同口径。
template <class ShardT>
Stat full_process(ShardT& shard, const std::vector<OrderRequest>& cmds, bool serialized,
                  std::uint64_t overhead, std::vector<std::uint64_t>& lat,
                  SinkCounters& counters) {
    std::vector<ExecutionReport> buf(kEventBufLocal);
    BufferSink sink(buf.data(), buf.size());
    lat.resize(cmds.size());
    for (std::size_t i = 0; i < cmds.size(); ++i) {
        const std::uint64_t a = tsc_begin(serialized);
        shard.process(cmds[i], sink);
        const std::uint64_t b = tsc_end(serialized);
        sink.clear();
        lat[i] = b - a;
    }
    counters = sink.counters();
    return stats_of(lat, overhead);
}

// ---- 阶段探针：把 process() 内部按阶段累计计时 ----
//
// 用普通 rdtsc 对（不用序列化）计时：一条新单有 4 个阶段，序列化每对 ~11ns、
// 4 对就是 44ns，会把 ~170ns 的命令搅得面目全非。普通 rdtsc 对实测 ~6.7ns，
// 报告时按"阶段调用次数 × 空测开销"扣除。
//
// 各阶段互不嵌套（Dispatch 结束才进 Validate，Match / Rest 顺序执行），
// 所以用一对静态变量记录当前阶段即可。
class StageProbe {
public:
    static constexpr bool kEnabled = true;

    static void enter(Stage s) noexcept {
        cur_   = static_cast<std::size_t>(s);
        start_ = TscClock::now();
    }
    static void leave() noexcept {
        const std::uint64_t d = TscClock::now() - start_;
        ticks_[cur_] += d;
        calls_[cur_] += 1;
    }

    static void reset() noexcept {
        for (std::size_t i = 0; i < kStageCount; ++i) {
            ticks_[i] = 0;
            calls_[i] = 0;
        }
    }
    static std::uint64_t ticks(std::size_t i) noexcept {
        return ticks_[i];
    }
    static std::uint64_t calls(std::size_t i) noexcept {
        return calls_[i];
    }

private:
    inline static std::uint64_t ticks_[kStageCount] = {};
    inline static std::uint64_t calls_[kStageCount] = {};
    inline static std::size_t   cur_                = 0;
    inline static std::uint64_t start_              = 0;
};

const char* stage_name(std::size_t i) noexcept {
    switch (static_cast<Stage>(i)) {
        case Stage::Dispatch: return "Dispatch (symbol -> matcher)";
        case Stage::Validate: return "Validate (dup check + price->level)";
        case Stage::Match:    return "Match (sweep levels, fills)";
        case Stage::Rest:     return "Rest (alloc + append + index insert)";
        case Stage::Cancel:   return "Cancel (find + unlink + erase)";
        case Stage::Count:    break;
    }
    return "?";
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        std::uint64_t v = 0;
        const bool has_value = (i + 1 < argc) && parse_u64(argv[i + 1], v);
        if (a == "--samples" && has_value) {
            opt.samples = v;
            ++i;
        } else if (a == "--products" && has_value) {
            opt.products = static_cast<std::uint32_t>(v);
            ++i;
        } else if (a == "--ticks" && has_value) {
            opt.ticks = static_cast<std::uint32_t>(v);
            ++i;
        } else if (a == "--seed" && has_value) {
            opt.seed = v;
            ++i;
        } else if (a == "--reps" && has_value) {
            opt.reps = static_cast<int>(v);
            ++i;
        } else if (a == "--cpu" && has_value && v <= 1024) {
            opt.cpu = static_cast<int>(v);
            ++i;
        } else if (a == "--timer") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "zrm_micro: --timer needs serialized|plain\n");
                return 1;
            }
            const std::string s = argv[++i];
            if (s == "serialized") {
                opt.serialized = true;
            } else if (s == "plain") {
                opt.serialized = false;
            } else {
                std::fprintf(stderr, "zrm_micro: --timer must be serialized|plain\n");
                return 1;
            }
        } else {
            std::fprintf(stderr,
                         "usage: zrm_micro [--samples N] [--products N] [--ticks N] "
                         "[--seed S] [--reps R] [--cpu N] [--timer serialized|plain]\n");
            return 1;
        }
    }
    if (opt.samples == 0 || opt.products == 0 || opt.ticks == 0 || opt.reps <= 0) {
        std::fprintf(stderr, "zrm_micro: samples/products/ticks/reps must be > 0\n");
        return 1;
    }

    if (opt.cpu >= 0) {
        std::string err;
        if (!affinity::pin_current_thread(opt.cpu, err)) {
            std::fprintf(stderr, "zrm_micro: pin to cpu %d failed: %s\n", opt.cpu, err.c_str());
            return 1;
        }
        std::printf("pinned to cpu %d\n", opt.cpu);
    }

    TscClock::calibrate();
    const std::uint64_t overhead = measure_timer_overhead(opt.serialized);
    std::printf("TSC: %.4f ns/tick (%.3f GHz); timer overhead %.1f ns — deducted\n",
                TscClock::ns_per_tick(), 1.0 / TscClock::ns_per_tick(),
                static_cast<double>(overhead) * TscClock::ns_per_tick());

    // 命令流：预热 + 计时各一份，订单号连续不重叠。
    const ShardConfig cfg = make_config(opt.products, opt.ticks);
    demo::GenState g;
    g.rng = opt.seed;
    const std::uint64_t warm_n = opt.samples / 10;
    std::vector<OrderRequest> warm;
    std::vector<OrderRequest> cmds;
    warm.reserve(static_cast<std::size_t>(warm_n));
    cmds.reserve(static_cast<std::size_t>(opt.samples));
    for (std::uint64_t i = 0; i < warm_n; ++i) {
        warm.push_back(demo::make_command(g, cfg));
    }
    for (std::uint64_t i = 0; i < opt.samples; ++i) {
        cmds.push_back(demo::make_command(g, cfg));
    }
    std::vector<order_id_t> ids;
    ids.reserve(cmds.size());
    for (const OrderRequest& c : cmds) {
        ids.push_back(c.order_id);
    }

    std::printf("config: products=%u ticks=%u samples=%" PRIu64 " reps=%d\n",
                opt.products, opt.ticks, opt.samples, opt.reps);
    std::printf("state: index 2^19 x 16B = 8 MiB, pool 2^18 x 64B = 16 MiB, "
                "levels %u x 16B x 2 sides x %u products = %.1f MiB\n",
                (opt.ticks + 63u) / 64u * 64u, opt.products,
                static_cast<double>((opt.ticks + 63u) / 64u * 64u) * 16.0 * 2.0 *
                    static_cast<double>(opt.products) / 1048576.0);

    std::vector<std::uint64_t> lat;

    // ---- 第一部分：小工作集 vs 生产工作集（同一个原语，两种尺寸）----
    // 小工作集：索引 2^12（64 KiB）、池 2^12（256 KiB），都进 L2。
    // 生产工作集：索引 2^19（8 MiB）、池 2^18（16 MiB），超出 L2，探测是随机 DRAM 访问。
    //
    // 两种尺寸交替跑 reps 轮，各自取"各轮 p50 的中位数"作为代表值，max 列是
    // "各轮 p50 的最大值"（即最慢那一轮的 p50，不是 p99——两者不要混）。
    std::printf("\n=== A. small vs production working set (same code) ===\n");
    std::printf("  %-22s %-30s %-30s %s\n", "primitive", "small (fits L2)", "production", "delta");

    auto ab = [&](const char* name, const Stat& small, const Stat& prod) {
        std::printf("  %-22s p50=%6.1f worstp50=%6.1f  p50=%6.1f worstp50=%6.1f  p50 %+6.1f\n",
                    name, small.p50, small.max, prod.p50, prod.max, prod.p50 - small.p50);
    };

    // 把 reps 轮各自的 p50（纳秒）汇总成"中位数 + 最慢一轮"。
    auto summarize_runs = [](std::vector<double>& runs, Stat& out) {
        std::sort(runs.begin(), runs.end());
        out.p50 = runs[runs.size() / 2];
        out.max = runs.back();
    };

    {
        // 索引探测：同一串订单号，分别查 2^12 与 2^19 的表。
        // 两种表按**相同负载因子**填充（各填容量的 1/4），探测链长度可比。
        // 2^19 的 1/4 = 131072 项 ≈ 100 万条命令流的活跃单量量级。
        constexpr std::size_t kSmallCap = 4096;
        constexpr std::size_t kProdCap  = kIndexPerShard;
        constexpr std::size_t kLoadNum  = 1;
        constexpr std::size_t kLoadDen  = 4;
        std::vector<double> ls, lp;
        for (int r = 0; r < opt.reps; ++r) {
            ls.push_back(probe_populated_index<OrderIndex<kSmallCap>>(
                kSmallCap * kLoadNum / kLoadDen, ids, opt.serialized, overhead, lat).p50);
            lp.push_back(probe_populated_index<OrderIndex<kProdCap>>(
                kProdCap * kLoadNum / kLoadDen, ids, opt.serialized, overhead, lat).p50);
        }
        Stat ss, sp;
        summarize_runs(ls, ss);
        summarize_runs(lp, sp);
        ab("index probe", ss, sp);
    }

    // ---- A0. 峰值活跃单数（A3 容量能降到多少的上限）----
    // 池容量必须 ≥ 峰值活跃单数，否则触发 kReasonBookFull（拒单，语义上不可接受）。
    // 索引容量又被 Shard 的静态断言绑在 ≥ 2 × 池容量上，所以这个数决定了 A3 的下限。
    {
        std::printf("\n=== A0. peak live orders (upper bound on how small A3 can go) ===\n");
        std::uint64_t book_full = 0;
        const std::uint32_t peak =
            peak_pool_usage<DefaultShard>(cfg, warm, cmds, &book_full);
        const std::uint32_t pool_cap = effective_order_capacity(cfg);
        std::printf("  products=%u samples=%" PRIu64 ": peak live orders = %u "
                    "(pool capacity %u, %.1f%% used)\n",
                    opt.products, opt.samples, peak, pool_cap,
                    100.0 * static_cast<double>(peak) /
                        static_cast<double>(pool_cap));
        std::printf("  kReasonBookFull count = %" PRIu64 "  %s\n", book_full,
                    book_full == 0 ? "(no rejection — capacity is sufficient)"
                                   : "(CAPACITY TOO SMALL for this stream)");
        std::printf("  smallest power-of-2 pool that fits: 2^%u -> index >= 2^%u\n",
                    static_cast<unsigned>(std::bit_width(peak == 0 ? 1u : peak)),
                    static_cast<unsigned>(std::bit_width(peak == 0 ? 1u : peak)) + 1u);
    }

    // ---- A1. 固定活跃单数，只改索引容量（A3 索引半边是否有用的判据）----
    //
    // Fibonacci 哈希把条目摊到**整张表**上，所以探测触及的缓存行数约等于
    // 容量 × 16B / 64B，而不是"活跃条目数 × 16B / 64B"。若成立，缩小容量能
    // 等比减少触及的内存——这正是 A3 的依据。
    //
    // 活跃单数固定为 kActive（真实负载量级），容量从 2^17 扫到 2^21，
    // 负载因子随之从 0.5 降到 0.03。表大小均远大于活跃条目，看的是容量本身的影响。
    {
        constexpr std::size_t kActive = 65536;
        std::printf("\n=== A1. index capacity sweep (active orders fixed at %zu) ===\n", kActive);
        std::printf("  %-12s %-12s %-10s %-12s %s\n",
                    "capacity", "table size", "load", "p50", "note");
        std::vector<double> base_p50;
        auto run_cap = [&](auto capacity_tag, const char* note) {
            constexpr std::size_t kCap = decltype(capacity_tag)::value;
            std::vector<double> runs;
            for (int r = 0; r < opt.reps; ++r) {
                runs.push_back(probe_populated_index<OrderIndex<kCap>>(
                    kActive, ids, opt.serialized, overhead, lat).p50);
            }
            Stat s;
            summarize_runs(runs, s);
            std::printf("  2^%-10zu %-12.2fMB %-10.3f p50=%7.1f   %s\n",
                        static_cast<std::size_t>(std::countr_zero(kCap)),
                        static_cast<double>(kCap) * 16.0 / 1048576.0,
                        static_cast<double>(kActive) / static_cast<double>(kCap),
                        s.p50, note);
            return s.p50;
        };
        base_p50.push_back(run_cap(std::integral_constant<std::size_t, std::size_t{1} << 17>{},
                                   "load 0.5 (Shard static_assert 下限)"));
        base_p50.push_back(run_cap(std::integral_constant<std::size_t, std::size_t{1} << 18>{},
                                   "生产配置 kIndexPerShard/2"));
        base_p50.push_back(run_cap(std::integral_constant<std::size_t, std::size_t{1} << 19>{},
                                   "生产配置 kIndexPerShard"));
        run_cap(std::integral_constant<std::size_t, std::size_t{1} << 20>{}, "2x 生产配置");
        run_cap(std::integral_constant<std::size_t, std::size_t{1} << 21>{}, "4x 生产配置");
        std::printf("  (if p50 grows with capacity, touched memory tracks table size, "
                    "not active orders)\n");
    }

    {
        // 池放堆上：OrderPool<2^18> 是 16 MiB 的 std::array，放栈上会溢出。
        // alloc+free 不改变池占用，可以安全复用同一个池多轮。
        const auto small_pool = std::make_unique<OrderPool<4096>>();
        const auto prod_pool  = std::make_unique<OrderPool<kOrdersPerShard>>();
        const std::size_t n = cmds.size();
        std::vector<double> ls, lp;
        for (int r = 0; r < opt.reps; ++r) {
            ls.push_back(pool_alloc_free(*small_pool, n, opt.serialized, overhead, lat).p50);
            lp.push_back(pool_alloc_free(*prod_pool, n, opt.serialized, overhead, lat).p50);
        }
        Stat ss, sp;
        summarize_runs(ls, ss);
        summarize_runs(lp, sp);
        ab("pool alloc+free", ss, sp);
    }

    // ---- 第二部分：整条 process，两种产品数（工作集差异的端到端体现）----
    std::printf("\n=== B. full process(): 1 product vs N products ===\n");
    std::printf("  %-22s %-30s %-30s %s\n", "", "1 product", "N products", "delta");
    {
        const ShardConfig cfg1 = make_config(1, opt.ticks);
        std::vector<double> l1, ln;
        SinkCounters c1{};
        SinkCounters cn{};
        for (int r = 0; r < opt.reps; ++r) {
            // 每轮重建分片并重新预热：复用会让第二轮起订单号全部撞上重单。
            const auto s1 = make_warmed_shard<DefaultShard>(cfg1, warm);
            const auto sn = make_warmed_shard<DefaultShard>(cfg, warm);
            l1.push_back(full_process(*s1, cmds, opt.serialized, overhead, lat, c1).p50);
            ln.push_back(full_process(*sn, cmds, opt.serialized, overhead, lat, cn).p50);
        }
        Stat ss, sp;
        summarize_runs(l1, ss);
        summarize_runs(ln, sp);
        ab("process()", ss, sp);
    }

    // ---- 第三部分：事件写与簿定位（生产工作集）----
    std::printf("\n=== C. event write & book locate (production working set) ===\n");
    {
        const Stat s = emit_only(cmds, opt.serialized, overhead, lat);
        print_row("emit one 64B report", s, "pure write, no ring");
    }
    {
        const auto sn = make_warmed_shard<DefaultShard>(cfg, warm);
        const Stat s = locate_book(*sn, cmds, opt.serialized, overhead, lat);
        print_row("book header -> best level", s, "read-only, 2 hops");
    }
    {
        const auto sn = make_warmed_shard<DefaultShard>(cfg, warm);
        SinkCounters c{};
        const Stat s = full_process(*sn, cmds, opt.serialized, overhead, lat, c);
        print_row("full process()", s, "reference");
    }

    // ---- 第四部分：process() 内部按阶段拆解（生产工作集）----
    //
    // 前面几节测的是"单个原语"；这一节把整条 process() 按阶段切开，
    // 看每个阶段在 170–200ns 的 p50 里各占多少。探针用普通 rdtsc 对（非序列化），
    // 按"调用次数 × 空测开销"扣除固定成本。
    std::printf("\n=== D. process() breakdown by stage (production working set) ===\n");
    {
        using ProbedShard = Shard<kOrdersPerShard, kIndexPerShard, StageProbe>;
        StageProbe::reset();
        auto ps = make_warmed_shard<ProbedShard>(cfg, warm);
        std::vector<ExecutionReport> buf(kEventBufLocal);
        BufferSink sink(buf.data(), buf.size());
        std::uint64_t total_ticks = 0;
        const std::uint64_t plain_overhead = measure_timer_overhead(false);
        for (const OrderRequest& c : cmds) {
            const std::uint64_t a = TscClock::now();
            ps->process(c, sink);
            const std::uint64_t b = TscClock::now();
            sink.clear();
            total_ticks += (b - a);
        }
        const double ns = TscClock::ns_per_tick();
        const double ov_ns = static_cast<double>(plain_overhead) * ns;
        std::uint64_t sum_ticks = 0;
        for (std::size_t i = 0; i < kStageCount; ++i) {
            sum_ticks += StageProbe::ticks(i);
        }
        std::printf("  %-40s %10s %10s %12s %8s\n",
                    "stage", "ns/cmd", "share", "calls/cmd", "calls");
        for (std::size_t i = 0; i < kStageCount; ++i) {
            const std::uint64_t calls = StageProbe::calls(i);
            if (calls == 0) {
                continue;
            }
            const double raw_ns = static_cast<double>(StageProbe::ticks(i)) * ns;
            // 扣除该阶段的探针固定成本（每次 enter/leave 一对 rdtsc）。
            const double net_ns = raw_ns - static_cast<double>(calls) * ov_ns;
            const double per_cmd = net_ns / static_cast<double>(cmds.size());
            const double share = sum_ticks != 0
                                     ? static_cast<double>(StageProbe::ticks(i)) /
                                           static_cast<double>(sum_ticks)
                                     : 0.0;
            std::printf("  %-40s %10.1f %9.1f%% %12.3f %8llu\n",
                        stage_name(i), per_cmd, share * 100.0,
                        static_cast<double>(calls) / static_cast<double>(cmds.size()),
                        static_cast<unsigned long long>(calls));
        }
        const double total_ns = static_cast<double>(total_ticks) * ns / static_cast<double>(cmds.size());
        std::uint64_t total_calls = 0;
        for (std::size_t i = 0; i < kStageCount; ++i) {
            total_calls += StageProbe::calls(i);
        }
        const double sum_net = (static_cast<double>(sum_ticks) * ns -
                                static_cast<double>(total_calls) * ov_ns) /
                               static_cast<double>(cmds.size());
        std::printf("  %-40s %10.1f\n", "sum of stages (net of probe cost)", sum_net);
        std::printf("  %-40s %10.1f\n", "whole process() (includes probe overhead)", total_ns);
        std::printf("  (probe cost: %.1f ns per enter/leave pair; %.2f stages/cmd on average)\n",
                    ov_ns, static_cast<double>(total_calls) / static_cast<double>(cmds.size()));
    }

    std::printf("\nHow to read this:\n");
    std::printf("  - Part A delta = cost of a cache miss on that structure (A3/A5 ceiling).\n");
    std::printf("  - Part B delta = cost of having many books (A1/A2 ceiling).\n");
    std::printf("  - Part C vs full process() = what fraction of a command each primitive is.\n");
    std::printf("  - Part D = where the time inside process() goes (stage breakdown).\n");
    return 0;
}
