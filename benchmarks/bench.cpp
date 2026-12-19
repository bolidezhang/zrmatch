// 内核微基准：默认直接调用 Shard::process，测纯撮合耗时（不含环、线程、进程）。
// 加 --ring 时另跑一组环基准：命令经 match_in 进撮合，事件经 RingSink 写 match_out
// 再由消费端读出（与 zrm_xbench 的端到端口径一致）：
//   吞吐 —— 3 线程：producer 写 match_in、consumer 批量取并撮合、distributor 排空 match_out；
//   RTT  —— 2 线程：producer 写完一条后兼作 distributor，等这条命令的终态回报被消费再收尾。
//
//   zrm_bench [samples] [--products N] [--ticks N] [--seed S] [--reps R] [--ring]
//             [--cpu N] [--cpu2 N] [--cpu3 N] [--realtime] [--spin yield|pause|nothing]
//
// 命令流预先生成；逐条延迟用"序列化的 rdtsc"夹住 process（lfence+rdtsc / rdtscp），
// 跑完后扣除空测开销（见 tsc_begin / measure_timer_overhead）。吞吐另跑一轮不逐条计时。

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "zrm/affinity.hpp"
#include "zrm/config.hpp"
#include "zrm/cpu.hpp"
#include "zrm/demo_gen.hpp"
#include "zrm/messages.hpp"
#include "zrm/ring_sink.hpp"
#include "zrm/rings.hpp"
#include "zrm/shard.hpp"
#include "zrm/sink.hpp"
#include "zrm/types.hpp"
#include "bench_spin.hpp"
#include "bench_tsc.hpp"

using namespace zrm;

namespace {

using zrm::bench::SpinMode;
using zrm::bench::latency_spin;
using zrm::bench::measure_timer_overhead;
using zrm::bench::tsc_begin;
using zrm::bench::tsc_end;

// 基准用的分片：与 DefaultShard 同尺寸（池 2^18、索引 2^19），与生产配置一致。
// 曾用 2^20/2^21（工作集 4 倍）保证"1000 产品 × 100 万命令
// 不池满"，但那是缓存局部性污染的来源：同负载 p50 从 ~47ns 涨到 ~176ns。
// 1000 产品 × 100 万命令的活单量受撤单流约束，远小于 2^18，不会池满。
using BenchShard = DefaultShard;

constexpr std::size_t kEventBuf = 65536;

struct Options {
    std::uint64_t samples  = 1000000;
    std::uint32_t products = 1000;
    std::uint32_t ticks    = 2048;
    std::uint64_t seed     = 1;
    int           reps     = 5;
    int           cpu      = -1;     // 绑定的逻辑核；-1 不绑
    int           cpu2     = -1;     // 环基准里 consumer 的核；-1 不绑
    int           cpu3     = -1;     // 环吞吐里 distributor 的核；-1 不绑
    bool          realtime = false;  // 高优先级（需权限）
    SpinMode      spin     = SpinMode::Pause;  // 忙等点的空转策略；pause 尾延迟最好
    bool          ring     = false;  // 另跑经过 match_in 环的双线程基准
    bool          serialized = true; // 逐条计时是否序列化（lfence+rdtsc / rdtscp）
};

struct Latency {
    double min = 0;
    double p50 = 0;
    double p90 = 0;
    double p99 = 0;
    double p999 = 0;
    double max = 0;
};

ShardConfig make_config(std::uint32_t products, std::uint32_t ticks) {
    ShardConfig cfg;
    cfg.shard_id = 0;
    for (std::uint32_t i = 0; i < products; ++i) {
        SymbolConfig s;
        s.id         = i;  // 稠密产品下标 0..N-1
        s.base_price = 10000;
        s.tick_size  = 1;
        s.num_ticks  = ticks;
        cfg.symbols.push_back(s);
    }
    return cfg;
}

std::vector<OrderRequest> generate(const ShardConfig& cfg, std::uint64_t n, demo::GenState& g) {
    std::vector<OrderRequest> out;
    out.reserve(static_cast<std::size_t>(n));
    for (std::uint64_t i = 0; i < n; ++i) {
        out.push_back(demo::make_command(g, cfg));
    }
    return out;
}

// 预热：把预热命令灌进簿、池、索引，使计时阶段处于稳态。
void warm_up(BenchShard& shard, BufferSink& sink, const std::vector<OrderRequest>& warm) {
    for (const OrderRequest& c : warm) {
        shard.process(c, sink);
        sink.clear();
    }
}

// 已排序的 tick 直方图 → 纳秒百分位。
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

Latency latency_pass(const ShardConfig& cfg, const std::vector<OrderRequest>& warm,
                     const std::vector<OrderRequest>& timed, std::vector<std::uint64_t>& lat,
                     SinkCounters& counters, bool serialized, std::uint64_t overhead_ticks) {
    BenchShard shard(cfg);
    std::vector<ExecutionReport> buf(kEventBuf);
    BufferSink sink(buf.data(), buf.size());
    warm_up(shard, sink, warm);

    lat.resize(timed.size());
    for (std::size_t i = 0; i < timed.size(); ++i) {
        const std::uint64_t a = tsc_begin(serialized);
        shard.process(timed[i], sink);
        const std::uint64_t b = tsc_end(serialized);
        // 扣除空测开销；不够扣时记 0（不会发生，除非 overhead 测得离谱）。
        const std::uint64_t d = b - a;
        lat[i] = d > overhead_ticks ? d - overhead_ticks : 0;
        sink.clear();
    }
    counters = sink.counters();
    return summarize(lat);
}

double throughput_pass(const ShardConfig& cfg, const std::vector<OrderRequest>& warm,
                       const std::vector<OrderRequest>& timed) {
    BenchShard shard(cfg);
    std::vector<ExecutionReport> buf(kEventBuf);
    BufferSink sink(buf.data(), buf.size());
    warm_up(shard, sink, warm);

    const std::uint64_t t0 = TscClock::now();
    for (const OrderRequest& c : timed) {
        shard.process(c, sink);
        sink.clear();
    }
    const std::uint64_t t1 = TscClock::now();
    const double ns = static_cast<double>(t1 - t0) * TscClock::ns_per_tick();
    return ns > 0.0 ? static_cast<double>(timed.size()) * 1.0e3 / ns : 0.0;  // M cmd/s
}

// ---------------------------------------------------------------- 环基准
//
// 与内核基准的区别：命令先经 match_in（SpscRingBuffer）跨线程传递，consumer 批量
// 取出后撮合，事件经 RingSink 写进 match_out（alloc_bulk/commit），再由消费端读出。
// 这样把两个环的 push/front_bulk/pop_bulk、跨核缓存行传递、批提交都算进去，
// 计时口径与 zrm_xbench 的端到端一致。
//
// 线程间用自旋握手同步，不 sleep：sleep 会让测出的数字混入调度延迟。

// 终态回报：非 Fill。Fill 只是成交明细，终态才是这条命令处理完毕。
bool is_terminal(const ExecutionReport& e) noexcept {
    return e.kind != static_cast<std::uint8_t>(ReportKind::Fill);
}

// RingSink 的 Spin 是编译期策略；基准的 --spin 是运行期选项，这里桥接一下。
struct ModeSpin {
    static SpinMode mode;
    static void hint() noexcept {
        latency_spin(mode);
    }
};
SpinMode ModeSpin::mode = SpinMode::Pause;

// 饱和吞吐：producer 尽力 push match_in，consumer 批量取并撮合、经 RingSink 写
// match_out，distributor 线程持续排空 match_out 并统计终态回报，直到全部到齐。
double ring_throughput(const ShardConfig& cfg, const std::vector<OrderRequest>& warm,
                       const std::vector<OrderRequest>& timed, std::uint32_t batch,
                       int consumer_cpu, int dist_cpu, bool realtime, SpinMode spin,
                       std::uint64_t& stalls_out, std::uint64_t& dropped_out) {
    auto in = std::make_unique<MatchIn>();
    auto out = std::make_unique<MatchOut>();
    BenchShard shard(cfg);
    std::vector<ExecutionReport> buf(kEventBuf);
    BufferSink warm_sink(buf.data(), buf.size());
    warm_up(shard, warm_sink, warm);

    ModeSpin::mode = spin;

    std::atomic<int> ready{0};
    std::atomic<int> go{0};
    std::atomic<std::uint64_t> t0{0};
    std::atomic<std::uint64_t> t1{0};
    std::atomic<std::uint64_t> stalls{0};
    std::atomic<std::uint64_t> dropped{0};

    // consumer：match_in -> process -> RingSink(match_out)
    std::thread consumer([&] {
        std::string err;
        if (consumer_cpu >= 0) {
            affinity::pin_current_thread(consumer_cpu, err);
        }
        if (realtime) {
            affinity::set_realtime_priority(err);
        }
        RingSink<MatchOut, ModeSpin> sink(*out, StopToken{});
        ready.fetch_add(1, std::memory_order_release);
        while (go.load(std::memory_order_acquire) == 0) {
            latency_spin(spin);
        }
        std::uint64_t seen = 0;
        while (seen < timed.size()) {
            std::size_t n = 0;
            const OrderRequest* b = in->front_bulk(batch, n);
            if (n != 0) {
                for (std::size_t i = 0; i < n; ++i) {
                    shard.process(b[i], sink);
                }
                sink.flush();
                in->pop_bulk(n);
                seen += n;
                continue;
            }
            latency_spin(spin);
        }
        stalls.store(sink.stalls(), std::memory_order_relaxed);
        dropped.store(sink.dropped(), std::memory_order_relaxed);
    });

    // distributor：排空 match_out，数终态回报。
    std::thread dist([&] {
        std::string err;
        if (dist_cpu >= 0) {
            affinity::pin_current_thread(dist_cpu, err);
        }
        if (realtime) {
            affinity::set_realtime_priority(err);
        }
        ready.fetch_add(1, std::memory_order_release);
        while (go.load(std::memory_order_acquire) == 0) {
            latency_spin(spin);
        }
        std::uint64_t terminals = 0;
        while (terminals < timed.size()) {
            std::size_t n = 0;
            const ExecutionReport* b = out->front_bulk(batch, n);
            if (n == 0) {
                latency_spin(spin);
                continue;
            }
            for (std::size_t i = 0; i < n; ++i) {
                if (is_terminal(b[i])) {
                    ++terminals;
                }
            }
            out->pop_bulk(n);
        }
        t1.store(TscClock::now(), std::memory_order_release);
    });

    ready.fetch_add(1, std::memory_order_release);
    while (ready.load(std::memory_order_acquire) < 3) {
        latency_spin(spin);
    }
    t0.store(TscClock::now(), std::memory_order_relaxed);
    go.store(1, std::memory_order_release);

    for (const OrderRequest& c : timed) {
        while (!in->try_push_value(c)) {
            latency_spin(spin);
        }
    }
    // 等 distributor 收齐全部终态回报并记录结束时间。
    while (t1.load(std::memory_order_acquire) == 0) {
        latency_spin(spin);
    }
    consumer.join();
    dist.join();
    stalls_out = stalls.load(std::memory_order_relaxed);
    dropped_out = dropped.load(std::memory_order_relaxed);

    const std::uint64_t a = t0.load(std::memory_order_relaxed);
    const std::uint64_t b = t1.load(std::memory_order_relaxed);
    const double ns = static_cast<double>(b - a) * TscClock::ns_per_tick();
    return ns > 0.0 ? static_cast<double>(timed.size()) * 1.0e3 / ns : 0.0;
}

// 单条往返延迟（非饱和）：producer 写一条 match_in，consumer 撮合后经 RingSink 写
// match_out 并提交；producer 兼作 distributor，等到这条命令的终态回报被消费再收尾。
// 计时口径与 zrm_xbench --mode latency 一致：入环前打 ts_in → 撮合 → 出口环可见。
// 两个 rdtsc 在同一台机器上，差值即往返 tick 数。
Latency ring_latency(const ShardConfig& cfg, const std::vector<OrderRequest>& warm,
                     const std::vector<OrderRequest>& timed, int consumer_cpu, bool realtime,
                     SpinMode spin, std::vector<std::uint64_t>& lat) {
    auto in = std::make_unique<MatchIn>();
    auto out = std::make_unique<MatchOut>();
    BenchShard shard(cfg);
    std::vector<ExecutionReport> buf(kEventBuf);
    BufferSink warm_sink(buf.data(), buf.size());
    warm_up(shard, warm_sink, warm);

    ModeSpin::mode = spin;

    std::atomic<int> ready{0};
    std::atomic<int> go{0};

    lat.clear();
    lat.reserve(timed.size());

    std::thread consumer([&] {
        std::string err;
        if (consumer_cpu >= 0) {
            affinity::pin_current_thread(consumer_cpu, err);
        }
        if (realtime) {
            affinity::set_realtime_priority(err);
        }
        RingSink<MatchOut, ModeSpin> sink(*out, StopToken{});
        ready.fetch_add(1, std::memory_order_release);
        while (go.load(std::memory_order_acquire) == 0) {
            latency_spin(spin);
        }
        std::uint64_t seen = 0;
        while (seen < timed.size()) {
            std::size_t n = 0;
            const OrderRequest* b = in->front_bulk(1, n);
            if (n == 0) {
                latency_spin(spin);
                continue;
            }
            for (std::size_t i = 0; i < n; ++i) {
                shard.process(b[i], sink);
            }
            sink.flush();
            in->pop_bulk(n);
            seen += n;
        }
    });

    ready.fetch_add(1, std::memory_order_release);
    while (ready.load(std::memory_order_acquire) < 2) {
        latency_spin(spin);
    }
    go.store(1, std::memory_order_release);

    // producer = sequencer + distributor：push 一条，等它的终态回报从 match_out 读出。
    for (std::size_t i = 0; i < timed.size(); ++i) {
        OrderRequest c = timed[i];
        c.ts_in = TscClock::now();  // 入环前打点
        while (!in->try_push_value(c)) {
            latency_spin(spin);
        }
        for (;;) {
            std::size_t n = 0;
            const ExecutionReport* b = out->front_bulk(64, n);
            if (n == 0) {
                latency_spin(spin);
                continue;
            }
            bool done = false;
            for (std::size_t k = 0; k < n; ++k) {
                if (is_terminal(b[k]) && b[k].order_id == c.order_id) {
                    const std::uint64_t now = TscClock::now();
                    const std::uint64_t stamp = TscClock::reconstruct(b[k].ts_in, now);
                    lat.push_back(now - stamp);
                    done = true;
                }
            }
            out->pop_bulk(n);
            if (done) {
                break;
            }
        }
    }
    consumer.join();
    return summarize(lat);
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0.0 : v[v.size() / 2];
}

// 一组多轮样本的最小值 / 最大值。空集返回 0。
struct MinMax {
    double min = 0;
    double max = 0;
};
MinMax minmax(const std::vector<double>& v) {
    if (v.empty()) {
        return {};
    }
    const auto mm = std::minmax_element(v.begin(), v.end());
    return MinMax{*mm.first, *mm.second};
}

bool parse_u64(const char* s, std::uint64_t& out) {
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s, &end, 10);
    if (end == s || *end != '\0') {
        return false;
    }
    out = static_cast<std::uint64_t>(v);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        std::uint64_t v = 0;
        const bool has_value = (i + 1 < argc) && parse_u64(argv[i + 1], v);
        if (a == "--products" && has_value) {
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
        } else if (a == "--cpu2" && has_value && v <= 1024) {
            opt.cpu2 = static_cast<int>(v);
            ++i;
        } else if (a == "--cpu3" && has_value && v <= 1024) {
            opt.cpu3 = static_cast<int>(v);
            ++i;
        } else if (a == "--ring") {
            opt.ring = true;
        } else if (a == "--timer") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "zrm_bench: --timer needs serialized|plain\n");
                return 1;
            }
            const std::string s = argv[++i];
            if (s == "serialized") {
                opt.serialized = true;
            } else if (s == "plain") {
                opt.serialized = false;
            } else {
                std::fprintf(stderr, "zrm_bench: --timer must be serialized|plain\n");
                return 1;
            }
        } else if (a == "--realtime") {
            opt.realtime = true;
        } else if (a == "--spin") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "zrm_bench: --spin needs yield|pause|nothing\n");
                return 1;
            }
            const std::string s = argv[++i];
            if (!zrm::bench::parse_spin(s, opt.spin)) {
                std::fprintf(stderr, "zrm_bench: --spin must be yield|pause|nothing\n");
                return 1;
            }
        } else if (a == "--cpus") {
            for (const auto& c : affinity::cpus()) {
                std::printf("cpu %-3u %s\n", c.index, c.performance ? "P" : "E");
            }
            std::printf("suggested: %d\n", affinity::preferred_performance_core());
            return 0;
        } else if (!a.empty() && a[0] != '-' && parse_u64(a.c_str(), v)) {
            opt.samples = v;
        } else {
            std::fprintf(stderr,
                         "usage: zrm_bench [samples] [--products N] [--ticks N] "
                         "[--seed S] [--reps R] [--cpu N] [--cpu2 N] [--cpu3 N] [--realtime] "
                         "[--spin yield|pause|nothing] [--timer serialized|plain] "
                         "[--ring] [--cpus]\n");
            return 1;
        }
    }
    if (opt.samples == 0 || opt.products == 0 || opt.ticks == 0 || opt.reps <= 0) {
        std::fprintf(stderr, "zrm_bench: samples/products/ticks/reps must be > 0\n");
        return 1;
    }

    // 绑核必须在计时之前：让预热与计时都在同一个核上，避免迁移带来的抖动。
    if (opt.cpu >= 0) {
        std::string err;
        if (!affinity::pin_current_thread(opt.cpu, err)) {
            std::fprintf(stderr, "zrm_bench: pin to cpu %d failed: %s\n", opt.cpu, err.c_str());
            return 1;
        }
        std::printf("pinned to cpu %d\n", opt.cpu);
    }
    if (opt.realtime) {
        std::string err;
        if (!affinity::set_realtime_priority(err)) {
            std::fprintf(stderr, "zrm_bench: realtime priority failed: %s\n", err.c_str());
        } else {
            std::printf("realtime priority set\n");
        }
    }

    TscClock::calibrate();
    std::printf("TSC calibrated: %.4f ns/tick (%.3f GHz)\n", TscClock::ns_per_tick(),
                1.0 / TscClock::ns_per_tick());

    const ShardConfig cfg = make_config(opt.products, opt.ticks);
    const std::uint64_t warm_n = opt.samples / 10;

    // 预热流与计时流的订单号连续且不重叠（同一 GenState 顺序生成）。
    demo::GenState g;
    g.rng = opt.seed;
    const std::vector<OrderRequest> warm = generate(cfg, warm_n, g);
    const std::vector<OrderRequest> timed = generate(cfg, opt.samples, g);

    const char* spin_name = zrm::bench::spin_name(opt.spin);
    std::printf("config: products=%u ticks=%u samples=%llu warmup=%llu seed=%llu reps=%d spin=%s\n",
                opt.products, opt.ticks, static_cast<unsigned long long>(opt.samples),
                static_cast<unsigned long long>(warm_n),
                static_cast<unsigned long long>(opt.seed), opt.reps, spin_name);

    // 空测开销：逐条延迟里的固定计时成本，报告时扣除。
    const std::uint64_t overhead_ticks = measure_timer_overhead(opt.serialized);
    const char* timer_name = "plain rdtsc";
    if (opt.serialized) {
        timer_name = ZRM_BENCH_SERIALIZED_TSC != 0 ? "serialized (lfence+rdtsc / rdtscp)"
                                                   : "plain rdtsc (serialized unavailable)";
    }
    std::printf("timer: %s, overhead=%.1f ns (%llu ticks) — deducted from per-command latency\n",
                timer_name, static_cast<double>(overhead_ticks) * TscClock::ns_per_tick(),
                static_cast<unsigned long long>(overhead_ticks));

    std::vector<double> mins, p50s, p90s, p99s, p999s, maxs, tps;
    std::vector<std::uint64_t> lat;
    SinkCounters counters{};
    for (int r = 0; r < opt.reps; ++r) {
        const Latency l = latency_pass(cfg, warm, timed, lat, counters, opt.serialized,
                                       overhead_ticks);
        mins.push_back(l.min);
        p50s.push_back(l.p50);
        p90s.push_back(l.p90);
        p99s.push_back(l.p99);
        p999s.push_back(l.p999);
        maxs.push_back(l.max);
        tps.push_back(throughput_pass(cfg, warm, timed));
    }

    // min / max 是全局极值：取所有轮里的最小与最大，不取中位数（中位数对极值无意义）。
    std::printf("\n=== kernel (pure matching, single thread, no rings) ===\n");
    std::printf("latency ns (median of %d reps): min=%.1f p50=%.1f p90=%.1f p99=%.1f "
                "p99.9=%.1f max=%.1f\n",
                opt.reps, minmax(mins).min, median(p50s), median(p90s), median(p99s),
                median(p999s), minmax(maxs).max);
    const MinMax tps_mm = minmax(tps);
    std::printf("throughput  (median of %d reps): %.2f M cmd/s  [min %.2f, max %.2f]\n",
                opt.reps, median(tps), tps_mm.min, tps_mm.max);
    std::printf("last pass: events=%llu fills=%llu rejected=%llu\n",
                static_cast<unsigned long long>(counters.events),
                static_cast<unsigned long long>(counters.fills),
                static_cast<unsigned long long>(counters.rejected));

    if (opt.ring) {
        std::vector<double> rtps;
        std::vector<std::uint64_t> rlat;
        std::vector<double> rmins, rp50s, rp90s, rp99s, rp999s, rmaxs;
        std::uint64_t last_stalls = 0;
        std::uint64_t last_dropped = 0;
        for (int r = 0; r < opt.reps; ++r) {
            std::uint64_t st = 0;
            std::uint64_t dr = 0;
            rtps.push_back(ring_throughput(cfg, warm, timed, 64, opt.cpu2, opt.cpu3,
                                           opt.realtime, opt.spin, st, dr));
            last_stalls = st;
            last_dropped = dr;
            const Latency l =
                ring_latency(cfg, warm, timed, opt.cpu2, opt.realtime, opt.spin, rlat);
            rmins.push_back(l.min);
            rp50s.push_back(l.p50);
            rp90s.push_back(l.p90);
            rp99s.push_back(l.p99);
            rp999s.push_back(l.p999);
            rmaxs.push_back(l.max);
        }
        std::printf("\n=== ring (match_in -> match -> match_out, 3 threads; RTT 2 threads) ===\n");
        const MinMax rtps_mm = minmax(rtps);
        std::printf("throughput  (median of %d reps, batch=64): %.2f M cmd/s  "
                    "[min %.2f, max %.2f]  stalls=%llu dropped=%llu\n",
                    opt.reps, median(rtps), rtps_mm.min, rtps_mm.max,
                    static_cast<unsigned long long>(last_stalls),
                    static_cast<unsigned long long>(last_dropped));
        std::printf("rtt ns      (median of %d reps, 1 cmd at a time, incl. match_out): "
                    "min=%.1f p50=%.1f p90=%.1f p99=%.1f p99.9=%.1f max=%.1f\n",
                    opt.reps, minmax(rmins).min, median(rp50s), median(rp90s), median(rp99s),
                    median(rp999s), minmax(rmaxs).max);
    }
    return 0;
}
