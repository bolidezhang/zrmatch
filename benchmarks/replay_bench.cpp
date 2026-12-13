// 对照基准：与 zrmatch_engine 回放同一条中性命令流，测纯撮合延迟。
//
// 背景：两个仓库各自的默认内核基准喂的命令流不同（我们的是含市价单/保护价/撤单的
// 混合流，引擎的是"买卖同价即成交"的最优路径），p50 相差约 8 倍，但那不是内核快慢，
// 是负载不同。本基准把命令流固定成一份中性 CSV，两侧回放同一份，才可比。
//
// 用法：
//   生成（只需在任一仓库跑一次，产出中性流文件）：
//     zrm_replay --gen mixed.csv --products 8 --count 1000000 --seed 1
//   回放（两侧各跑，喂同一个文件）：
//     zrm_replay --replay mixed.csv --reps 3 --cpu 12
//     zrm_bench  --replay mixed.csv --reps 3 --kernel-core 12   （引擎侧）
//
// 中性流格式（每行一条，无表头；枚举值与两侧一致）：
//   seq,order_id,price,qty,symbol,user_id,side,type,op
//   side: 0=Buy 1=Sell   type: 0=Limit 1=Market 2=MarketProtected   op: 0=New 1=Cancel
//
// 计时口径与两侧内核基准一致：rdtsc 夹住单条 process/on_command，逐条进直方图；
// 吞吐另跑一轮不逐条计时。命令流前 10% 作预热（不计入统计），使簿状态连续。
//
// 注意：两侧撮合语义实现可能不同（如保护价市价单余量挂簿 vs 撤销），同一条命令
// 可能产生不同成交结果与事件数。延迟对比反映的是"整套实现"的差异，其中含语义差。

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "zrm/affinity.hpp"
#include "zrm/config.hpp"
#include "zrm/cpu.hpp"
#include "zrm/demo_gen.hpp"
#include "zrm/messages.hpp"
#include "zrm/shard.hpp"
#include "zrm/sink.hpp"
#include "zrm/types.hpp"

using namespace zrm;

namespace {

// 与 zrmatch_engine 内核基准同尺寸的池/索引（2^18 / 2^19），保证工作集可比。
// 默认 Shard 就是这一尺寸（kOrdersPerShard / kIndexPerShard）。
//
// 实测教训：把池/索引放大到 2^20 / 2^21（工作集 4 倍）后，同一负载的 p50 从 ~47ns
// 涨到 ~176ns、吞吐从 ~21M 掉到 ~9M——纯粹是缓存局部性变差，与撮合算法无关。
// 内核基准若要跨仓库对比，池/索引尺寸必须一致，否则量到的是内存层次差异。
using BenchShard = DefaultShard;

constexpr std::size_t kEventBuf = 65536;

struct Options {
    std::string   gen_path;
    std::string   replay_path;
    std::uint32_t products = 8;
    std::uint64_t count    = 1000000;
    std::uint64_t seed     = 1;
    std::int64_t  base     = 1000;
    std::int64_t  tick     = 1;
    std::uint32_t ticks    = 2048;
    int           reps     = 3;
    int           cpu      = -1;
    bool          realtime = false;
    double        warm_frac = 0.1;  // 命令流前 10% 作预热，不计入统计
};

struct Latency {
    double min  = 0;
    double p50  = 0;
    double p90  = 0;
    double p99  = 0;
    double p999 = 0;
    double max  = 0;
};

struct Row {
    std::uint64_t seq      = 0;
    std::uint64_t order_id = 0;
    std::int64_t  price    = 0;
    std::int64_t  qty      = 0;
    std::uint32_t symbol   = 0;
    std::uint32_t user_id  = 0;
    std::uint32_t side     = 0;
    std::uint32_t type     = 0;
    std::uint32_t op       = 0;
};

void usage() {
    std::fputs(
        "usage: zrm_replay --gen <file> | --replay <file>\n"
        "  --gen FILE        生成中性命令流（--products/--count/--seed/--base/--tick/--ticks）\n"
        "  --replay FILE     回放中性命令流（--reps/--cpu/--warm-frac）\n"
        "  --products N      生成时的产品数（默认 8）\n"
        "  --count N         生成时的命令数（默认 1000000）\n"
        "  --seed S          生成随机种子（默认 1）\n"
        "  --base P          价格带下边界（默认 1000）\n"
        "  --tick P          最小价格变动（默认 1）\n"
        "  --ticks N         价格档数（默认 2048）\n"
        "  --reps R          回放轮数（默认 3）\n"
        "  --cpu N           绑定逻辑核（-1 不绑）\n"
        "  --realtime        提高线程优先级（需权限）\n"
        "  --warm-frac F     前 F 比例作预热（默认 0.1）\n",
        stderr);
}

ShardConfig make_config(const Options& opt) {
    ShardConfig cfg;
    cfg.shard_id = 0;
    for (std::uint32_t i = 0; i < opt.products; ++i) {
        SymbolConfig s;
        s.id         = i;
        s.base_price = static_cast<price_t>(opt.base);
        s.tick_size  = static_cast<price_t>(opt.tick);
        s.num_ticks  = opt.ticks;
        cfg.symbols.push_back(s);
    }
    return cfg;
}

int generate(const Options& opt) {
    const ShardConfig cfg = make_config(opt);
    std::FILE* f = std::fopen(opt.gen_path.c_str(), "wb");
    if (f == nullptr) {
        std::fprintf(stderr, "zrm_replay: cannot open %s for writing\n", opt.gen_path.c_str());
        return 1;
    }
    demo::GenState g;
    g.rng = opt.seed;
    for (std::uint64_t i = 0; i < opt.count; ++i) {
        const OrderRequest c = demo::make_command(g, cfg);
        std::fprintf(f, "%llu,%llu,%lld,%lld,%u,%u,%u,%u,%u\n",
                     static_cast<unsigned long long>(c.seq),
                     static_cast<unsigned long long>(c.order_id),
                     static_cast<long long>(c.price),
                     static_cast<long long>(c.qty),
                     static_cast<unsigned>(c.symbol),
                     static_cast<unsigned>(c.user_id),
                     static_cast<unsigned>(c.side),
                     static_cast<unsigned>(c.type),
                     static_cast<unsigned>(c.op));
    }
    std::fclose(f);
    std::printf("generated %llu commands -> %s (products=%u base=%lld tick=%lld ticks=%u)\n",
                static_cast<unsigned long long>(opt.count), opt.gen_path.c_str(), opt.products,
                static_cast<long long>(opt.base), static_cast<long long>(opt.tick), opt.ticks);
    return 0;
}

int load_rows(const std::string& path, std::vector<Row>& out) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        std::fprintf(stderr, "zrm_replay: cannot open %s\n", path.c_str());
        return 1;
    }
    char line[256];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        unsigned long long seq = 0, order_id = 0;
        long long price = 0, qty = 0;
        unsigned symbol = 0, user_id = 0, side = 0, type = 0, op = 0;
        const int n = std::sscanf(line, "%llu,%llu,%lld,%lld,%u,%u,%u,%u,%u",
                                  &seq, &order_id, &price, &qty,
                                  &symbol, &user_id, &side, &type, &op);
        if (n == 9) {
            Row r;
            r.seq      = seq;
            r.order_id = order_id;
            r.price    = price;
            r.qty      = qty;
            r.symbol   = symbol;
            r.user_id  = user_id;
            r.side     = side;
            r.type     = type;
            r.op       = op;
            out.push_back(r);
        }
    }
    std::fclose(f);
    return 0;
}

OrderRequest to_request(const Row& r) {
    OrderRequest c{};
    c.seq      = r.seq;
    c.order_id = r.order_id;
    c.price    = static_cast<price_t>(r.price);
    c.qty      = static_cast<qty_t>(r.qty);
    c.symbol   = static_cast<symbol_t>(r.symbol);
    c.user_id  = static_cast<user_t>(r.user_id);
    c.side     = static_cast<std::uint8_t>(r.side);
    c.type     = static_cast<std::uint8_t>(r.type);
    c.op       = static_cast<std::uint8_t>(r.op);
    return c;
}

Latency summarize(std::vector<std::uint64_t>& lat) {
    std::sort(lat.begin(), lat.end());
    const double ns = TscClock::ns_per_tick();
    const std::size_t n = lat.size();
    auto at = [&](double pct) {
        const std::size_t idx =
            static_cast<std::size_t>(pct / 100.0 * static_cast<double>(n - 1));
        return static_cast<double>(lat[idx]) * ns;
    };
    Latency r;
    r.min  = static_cast<double>(lat.front()) * ns;
    r.p50  = at(50.0);
    r.p90  = at(90.0);
    r.p99  = at(99.0);
    r.p999 = at(99.9);
    r.max  = static_cast<double>(lat.back()) * ns;
    return r;
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

Latency one_latency_pass(const Options& opt, const std::vector<OrderRequest>& cmds,
                         std::size_t warm_n, std::vector<std::uint64_t>& lat,
                         SinkCounters& counters) {
    std::uint32_t max_sym = 0;
    for (const OrderRequest& c : cmds) {
        max_sym = std::max(max_sym, c.symbol);
    }
    Options o = opt;
    o.products = max_sym + 1;
    const ShardConfig cfg = make_config(o);

    BenchShard shard(cfg);
    std::vector<ExecutionReport> buf(kEventBuf);
    BufferSink sink(buf.data(), buf.size());

    for (std::size_t i = 0; i < warm_n; ++i) {
        shard.process(cmds[i], sink);
        sink.clear();
    }
    const std::size_t timed_n = cmds.size() - warm_n;
    lat.resize(timed_n);
    for (std::size_t i = 0; i < timed_n; ++i) {
        const std::uint64_t a = TscClock::now();
        shard.process(cmds[warm_n + i], sink);
        const std::uint64_t b = TscClock::now();
        lat[i] = b - a;
        sink.clear();
    }
    counters = sink.counters();
    return summarize(lat);
}

double one_throughput_pass(const Options& opt, const std::vector<OrderRequest>& cmds,
                           std::size_t warm_n) {
    std::uint32_t max_sym = 0;
    for (const OrderRequest& c : cmds) {
        max_sym = std::max(max_sym, c.symbol);
    }
    Options o = opt;
    o.products = max_sym + 1;
    const ShardConfig cfg = make_config(o);

    BenchShard shard(cfg);
    std::vector<ExecutionReport> buf(kEventBuf);
    BufferSink sink(buf.data(), buf.size());

    for (std::size_t i = 0; i < warm_n; ++i) {
        shard.process(cmds[i], sink);
        sink.clear();
    }
    const std::size_t timed_n = cmds.size() - warm_n;
    const std::uint64_t t0 = TscClock::now();
    for (std::size_t i = 0; i < timed_n; ++i) {
        shard.process(cmds[warm_n + i], sink);
        sink.clear();
    }
    const std::uint64_t t1 = TscClock::now();
    const double ns = static_cast<double>(t1 - t0) * TscClock::ns_per_tick();
    return ns > 0.0 ? static_cast<double>(timed_n) * 1.0e3 / ns : 0.0;
}

int replay(const Options& opt) {
    std::vector<Row> rows;
    if (load_rows(opt.replay_path, rows) != 0) {
        return 1;
    }
    if (rows.size() < 2) {
        std::fprintf(stderr, "zrm_replay: %s has too few rows\n", opt.replay_path.c_str());
        return 1;
    }
    std::vector<OrderRequest> cmds;
    cmds.reserve(rows.size());
    for (const Row& r : rows) {
        cmds.push_back(to_request(r));
    }
    const std::size_t warm_n = static_cast<std::size_t>(
        opt.warm_frac * static_cast<double>(cmds.size()));

    std::vector<double> p50s, p90s, p99s, p999s, tps;
    std::vector<std::uint64_t> lat;
    Latency last{};
    SinkCounters counters{};
    for (int r = 0; r < opt.reps; ++r) {
        const Latency l = one_latency_pass(opt, cmds, warm_n, lat, counters);
        p50s.push_back(l.p50);
        p90s.push_back(l.p90);
        p99s.push_back(l.p99);
        p999s.push_back(l.p999);
        tps.push_back(one_throughput_pass(opt, cmds, warm_n));
        last = l;
    }

    std::printf("replay: %s (%zu commands, warmup=%zu)\n", opt.replay_path.c_str(), cmds.size(),
                warm_n);
    std::printf("latency ns (median of %d reps): min=%.1f p50=%.1f p90=%.1f p99=%.1f "
                "p99.9=%.1f max=%.1f\n",
                opt.reps, last.min, median(p50s), median(p90s), median(p99s), median(p999s),
                last.max);
    std::printf("throughput (median of %d reps): %.2f M cmd/s\n", opt.reps, median(tps));
    std::printf("last pass: events=%llu fills=%llu rejected=%llu\n",
                static_cast<unsigned long long>(counters.events),
                static_cast<unsigned long long>(counters.fills),
                static_cast<unsigned long long>(counters.rejected));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&](const char*& out) {
            if (i + 1 >= argc) {
                return false;
            }
            out = argv[++i];
            return true;
        };
        const char* v = nullptr;
        if (a == "--help" || a == "-h") {
            usage();
            return 0;
        } else if (a == "--gen") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.gen_path = v;
        } else if (a == "--replay") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.replay_path = v;
        } else if (a == "--products") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.products = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
        } else if (a == "--count") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.count = std::strtoull(v, nullptr, 10);
        } else if (a == "--seed") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.seed = std::strtoull(v, nullptr, 10);
        } else if (a == "--base") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.base = std::strtoll(v, nullptr, 10);
        } else if (a == "--tick") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.tick = std::strtoll(v, nullptr, 10);
        } else if (a == "--ticks") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.ticks = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
        } else if (a == "--reps") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.reps = std::atoi(v);
        } else if (a == "--cpu") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.cpu = std::atoi(v);
        } else if (a == "--realtime") {
            opt.realtime = true;
        } else if (a == "--warm-frac") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.warm_frac = std::atof(v);
        } else {
            std::fprintf(stderr, "zrm_replay: unknown argument: %s\n", a.c_str());
            usage();
            return 1;
        }
    }
    if (opt.gen_path.empty() == opt.replay_path.empty()) {
        std::fprintf(stderr, "zrm_replay: exactly one of --gen / --replay is required\n");
        usage();
        return 1;
    }
    if (opt.reps <= 0) {
        opt.reps = 1;
    }

    std::string err;
    if (opt.cpu >= 0) {
        if (!affinity::pin_current_thread(opt.cpu, err)) {
            std::fprintf(stderr, "zrm_replay: pin to cpu %d failed: %s\n", opt.cpu, err.c_str());
            return 1;
        }
        std::printf("pinned to cpu %d\n", opt.cpu);
    }
    if (opt.realtime) {
        if (!affinity::set_realtime_priority(err)) {
            std::fprintf(stderr, "zrm_replay: realtime priority failed: %s\n", err.c_str());
        } else {
            std::printf("realtime priority set\n");
        }
    }
    TscClock::calibrate();

    if (!opt.gen_path.empty()) {
        return generate(opt);
    }
    return replay(opt);
}
