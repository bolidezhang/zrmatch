// 跨进程基准：附着到**已在运行**的 zrmatch 撮合进程的共享段，本进程同时扮演
// sequencer（写 match_in）与 distributor（读 match_out），测真实三进程链路的数字。
//
// 用法：
//   1) 先启动撮合进程：  zrmatch --config config/shard0.json matcher --cpu 12
//      （集群配置：  zrmatch --config config/cluster.json --shard 0 matcher --cpu 12）
//   2) 再跑本基准：      zrm_xbench --config config/shard0.json --count 1000000
//      （集群配置：  zrm_xbench --config config/cluster.json --shard 0 --count 1000000）
//
// 两种模式：
//   --mode throughput（默认）—— 双线程：sequencer 尽力 push，distributor 持续排空，
//       测整链路吞吐（命令/秒）。结束条件是"已收到 N 条终态回报"。
//   --mode latency —— 单线程交替：push 一条、等它的终态回报到达再 push 下一条，
//       测每条命令从入环到回报被消费的端到端延迟。
//
// 集群配置：--shard <id> 指定附着到哪个分片（与 zrmatch --shard 语义一致）；
//   --all-shards（仅 throughput）对集群配置里的**所有分片**各起一对
//   sequencer/distributor 线程并发压测，输出每分片吞吐与聚合吞吐。
//
// 终态回报的定义：每条命令恰好产生一条终态回报（Accepted / Rejected / Canceled /
// CancelRejected），之前可能有 0..k 条 Fill。因此"终态回报数 == 已处理命令数"，
// 用它做完成判定，不依赖撮合进程发布计数（那个每 4096 批才更新一次，有滞后）。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "zrm/affinity.hpp"
#include "zrm/config.hpp"
#include "zrm/cpu.hpp"
#include "zrm/demo_gen.hpp"
#include "zrm/messages.hpp"
#include "zrm/segment.hpp"
#include "zrm/types.hpp"
#include "bench_spin.hpp"

using namespace zrm;

namespace {

using zrm::bench::SpinMode;
using zrm::bench::latency_spin;

struct Options {
    std::string   config_path;
    std::string   instance = "default";
    bool          instance_given = false;  // --instance 显式给出时覆盖集群配置的 instance
    std::uint32_t shard    = 0;            // 集群配置下要附着的分片号
    bool          has_shard = false;       // 是否显式给了 --shard
    bool          all_shards = false;      // 集群配置：并发压测所有分片（仅 throughput）
    bool          quiet_diag = false;      // 不打印每轮 [diag] 行（多分片并发时避免交错）
    std::string   mode     = "throughput";  // throughput | latency
    std::uint64_t count    = 1000000;
    std::uint64_t seed     = 1;
    std::uint64_t id_base  = 0;      // 订单号起始偏移；对同一长驻 matcher 重复跑时必须换值
    std::uint32_t batch    = 64;
    std::uint32_t wait_ms  = 5000;   // 等撮合进程就绪的超时
    int           reps     = 1;      // 多轮重复；每轮取新的一段订单号，互不冲突
    int           warm_reps = 0;     // 不计入统计的预热轮数（消除冷启动爬升）
    int           cpu      = -1;     // 绑本进程主线程（sequencer / latency 线程）
    int           cpu2     = -1;     // 绑 distributor 线程（仅 throughput）
    bool          realtime = false;  // 主线程与 distributor 线程都提为高优先级
    SpinMode      spin     = SpinMode::Pause;  // 所有忙等点的空转策略；pause 尾延迟最好
    bool          stop     = false;  // 结束后请求撮合进程停机
};

struct Latency {
    double min  = 0;
    double p50  = 0;
    double p90  = 0;
    double p99  = 0;
    double p999 = 0;
    double max  = 0;
};

Latency summarize(std::vector<std::uint64_t>& lat) {
    Latency r;
    if (lat.empty()) {
        return r;
    }
    std::sort(lat.begin(), lat.end());
    const double ns = TscClock::ns_per_tick();
    const std::size_t n = lat.size();
    auto at = [&](double pct) {
        const std::size_t idx =
            static_cast<std::size_t>(pct / 100.0 * static_cast<double>(n - 1));
        return static_cast<double>(lat[idx]) * ns;
    };
    r.min  = static_cast<double>(lat.front()) * ns;
    r.p50  = at(50.0);
    r.p90  = at(90.0);
    r.p99  = at(99.0);
    r.p999 = at(99.9);
    r.max  = static_cast<double>(lat.back()) * ns;
    return r;
}

// 终态回报：非 Fill。Fill 只是成交明细，终态才是这条命令处理完毕。
bool is_terminal(const ExecutionReport& e) noexcept {
    return e.kind != static_cast<std::uint8_t>(ReportKind::Fill);
}

// 等撮合进程进入 running。返回 false 表示超时或已停机。
bool wait_running(Segment& seg, std::uint32_t wait_ms) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    SegmentControl& ctl = seg.control();
    for (;;) {
        const std::uint32_t st = ctl.state.load(std::memory_order_acquire);
        if (st == kStateRunning) {
            return true;
        }
        if (st == kStateStopped) {
            std::fprintf(stderr, "zrm_xbench: matcher is stopped\n");
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            std::fprintf(stderr, "zrm_xbench: matcher not running after %u ms\n", wait_ms);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// 把 match_out 里现有的事件全部消费掉（丢弃）。用于开始计时前排空残留。
void drain_all(MatchOut& out, std::uint32_t batch) {
    for (;;) {
        std::size_t n = 0;
        if (out.front_bulk(batch, n) == nullptr || n == 0) {
            break;
        }
        out.pop_bulk(n);
    }
}

// 自旋 push 一条命令；环满时按 spin 策略空转（撮合进程在另一个进程里消费）。
void push_one(MatchIn& in, const OrderRequest& c, SpinMode spin) {
    while (!in.try_push_value(c)) {
        latency_spin(spin);
    }
}

// ---------------------------------------------------------------- throughput

// 单分片吞吐计时窗口（--all-shards 需要各分片的时间段来算聚合吞吐）。
struct ThroughputWindow {
    double mcmd = 0;
    std::chrono::steady_clock::time_point begin;
    std::chrono::steady_clock::time_point end;
};

ThroughputWindow run_throughput(Segment& seg,
                                const std::vector<OrderRequest>& warm,
                                const std::vector<OrderRequest>& timed, const Options& opt) {
    MatchIn& in = seg.match_in();
    MatchOut& out = seg.match_out();

    const std::uint64_t warm_n = warm.size();
    const std::uint64_t total  = warm_n + timed.size();

    std::atomic<bool>     go{false};
    std::atomic<std::uint64_t> terminals{0};
    std::atomic<std::uint64_t> t_end{0};

    // distributor 线程：持续排空 match_out，统计终态回报数。
    std::thread pub([&] {
        std::string err;
        if (opt.cpu2 >= 0) {
            affinity::pin_current_thread(opt.cpu2, err);
        }
        if (opt.realtime) {
            affinity::set_realtime_priority(err);
        }
        while (go.load(std::memory_order_acquire) == false) {
            latency_spin(opt.spin);
        }
        for (;;) {
            std::size_t n = 0;
            const ExecutionReport* b = out.front_bulk(opt.batch, n);
            if (n != 0) {
                std::uint64_t t = terminals.load(std::memory_order_relaxed);
                for (std::size_t i = 0; i < n; ++i) {
                    if (is_terminal(b[i])) {
                        ++t;
                    }
                }
                terminals.store(t, std::memory_order_relaxed);
                out.pop_bulk(n);
                if (t >= total) {
                    t_end.store(TscClock::now(), std::memory_order_release);
                    break;
                }
                continue;
            }
            if (terminals.load(std::memory_order_relaxed) >= total) {
                t_end.store(TscClock::now(), std::memory_order_release);
                break;
            }
            latency_spin(opt.spin);
        }
    });

    go.store(true, std::memory_order_release);

    // 预热：灌入 warm 并等它们全部处理完，再开始计时。
    for (const OrderRequest& c : warm) {
        push_one(in, c, opt.spin);
    }
    while (terminals.load(std::memory_order_acquire) < warm_n) {
        latency_spin(opt.spin);
    }

    const auto wall0 = std::chrono::steady_clock::now();
    const std::uint64_t t0 = TscClock::now();
    for (const OrderRequest& c : timed) {
        push_one(in, c, opt.spin);
    }
    while (t_end.load(std::memory_order_acquire) == 0) {
        latency_spin(opt.spin);
    }
    pub.join();

    const std::uint64_t t1 = t_end.load(std::memory_order_acquire);
    const auto wall1 = std::chrono::steady_clock::now();
    const double ns = static_cast<double>(t1 - t0) * TscClock::ns_per_tick();
    const double wall_ns =
        std::chrono::duration<double, std::nano>(wall1 - wall0).count();
    // 诊断：TSC 与墙钟两种口径对照，终态计数核对（多分片并发时关闭，避免输出交错）。
    if (!opt.quiet_diag) {
        std::printf("  [diag] tsc_elapsed=%.1f ms  wall_elapsed=%.1f ms  terminals=%" PRIu64
                "/%" PRIu64 "\n",
                    ns / 1.0e6, wall_ns / 1.0e6,
                    terminals.load(std::memory_order_relaxed), total);
    }
    ThroughputWindow w;
    w.mcmd  = wall_ns > 0.0 ? static_cast<double>(timed.size()) * 1.0e3 / wall_ns : 0.0;
    w.begin = wall0;
    w.end   = wall1;
    return w;
}

// ---------------------------------------------------------------- latency

Latency run_latency(Segment& seg,
                    const std::vector<OrderRequest>& warm,
                    const std::vector<OrderRequest>& timed, const Options& opt) {
    MatchIn& in = seg.match_in();
    MatchOut& out = seg.match_out();

    // 预热：灌入 warm 并等到终态回报，丢弃其延迟。
    for (const OrderRequest& c : warm) {
        push_one(in, c, opt.spin);
    }
    std::uint64_t warm_done = 0;
    while (warm_done < warm.size()) {
        std::size_t n = 0;
        const ExecutionReport* b = out.front_bulk(opt.batch, n);
        if (n == 0) {
            latency_spin(opt.spin);
            continue;
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (is_terminal(b[i])) {
                ++warm_done;
            }
        }
        out.pop_bulk(n);
    }
    drain_all(out, opt.batch);

    std::vector<std::uint64_t> lat;
    lat.reserve(timed.size());

    for (const OrderRequest& c : timed) {
        OrderRequest cmd = c;
        cmd.ts_in = TscClock::now();  // 入环前打点
        push_one(in, cmd, opt.spin);
        // 等到这条命令的终态回报：kind 非 Fill 且 order_id 匹配。
        for (;;) {
            std::size_t n = 0;
            const ExecutionReport* b = out.front_bulk(opt.batch, n);
            if (n == 0) {
                latency_spin(opt.spin);
                continue;
            }
            bool done = false;
            for (std::size_t i = 0; i < n; ++i) {
                if (is_terminal(b[i]) && b[i].order_id == cmd.order_id) {
                    const std::uint64_t now = TscClock::now();
                    const std::uint64_t stamp = TscClock::reconstruct(b[i].ts_in, now);
                    lat.push_back(now - stamp);
                    done = true;
                }
            }
            out.pop_bulk(n);
            if (done) {
                break;
            }
        }
    }
    return summarize(lat);
}

// ---------------------------------------------------------------- all shards

// 对集群配置里的所有分片并发压测（仅吞吐模式）：
// 每个分片一对线程（sequencer 推命令 + distributor 排空回报），各自独立计时窗口。
// 输出每分片吞吐与"聚合吞吐 = 各分片命令总数 / 各分片窗口的并集时长"。
// 线程不绑核（由 OS 调度）；分片数较多时请配合 --warmup-reps 与干净 matcher。
int run_all_shards(const std::vector<ShardEntry>& shards, const Options& opt) {
    std::string err;
    if (opt.realtime) {
        if (!affinity::set_realtime_priority(err)) {
            std::fprintf(stderr, "zrm_xbench: realtime priority failed: %s\n", err.c_str());
        } else {
            std::printf("main thread: realtime priority set\n");
        }
    }
    TscClock::calibrate();
    std::printf("TSC calibrated: %.4f ns/tick (%.3f GHz)\n", TscClock::ns_per_tick(),
                1.0 / TscClock::ns_per_tick());

    // 附着所有分片段并等 running。
    const std::size_t nsh = shards.size();
    std::vector<std::unique_ptr<Segment>> segs;
    segs.reserve(nsh);
    for (const ShardEntry& e : shards) {
        auto s = std::make_unique<Segment>();
        if (!s->attach(opt.instance, e.cfg, err)) {
            std::fprintf(stderr,
                         "zrm_xbench: cannot attach shard %u: %s\n"
                         "  start the cluster first:\n"
                         "    zrmatch --config %s master\n",
                         e.cfg.shard_id, err.c_str(), opt.config_path.c_str());
            return 2;
        }
        std::printf("attached to segment: %s\n", s->name().c_str());
        segs.push_back(std::move(s));
    }
    for (std::unique_ptr<Segment>& s : segs) {
        if (!wait_running(*s, opt.wait_ms)) {
            return 3;
        }
    }

    const std::uint64_t warm_n = opt.count / 10;
    const char* spin_name = zrm::bench::spin_name(opt.spin);
    std::printf("config: cluster shards=%zu count=%" PRIu64 " warmup=%" PRIu64 " seed=%" PRIu64
                " mode=throughput batch=%u reps=%d spin=%s\n",
                nsh, opt.count, warm_n, opt.seed, opt.batch, opt.reps, spin_name);

    // 每分片一份命令流：种子按分片号错开，订单号各自从 id_base 起（分片段互不相干）。
    std::vector<demo::GenState> gens(nsh);
    for (std::size_t i = 0; i < nsh; ++i) {
        gens[i].rng = opt.seed + static_cast<std::uint64_t>(shards[i].cfg.shard_id) * 1000003ull;
        gens[i].next_id = opt.id_base == 0 ? 1 : opt.id_base;
    }

    std::vector<double> agg;  // 每轮聚合吞吐（M cmd/s）
    const int total_reps = opt.warm_reps + opt.reps;
    for (int r = 0; r < total_reps; ++r) {
        const bool warm = r < opt.warm_reps;
        std::vector<std::vector<OrderRequest>> warms(nsh), timeds(nsh);
        for (std::size_t i = 0; i < nsh; ++i) {
            warms[i].reserve(static_cast<std::size_t>(warm_n));
            for (std::uint64_t k = 0; k < warm_n; ++k) {
                warms[i].push_back(demo::make_command(gens[i], shards[i].cfg));
            }
            timeds[i].reserve(static_cast<std::size_t>(opt.count));
            for (std::uint64_t k = 0; k < opt.count; ++k) {
                timeds[i].push_back(demo::make_command(gens[i], shards[i].cfg));
            }
            drain_all(segs[i]->match_out(), opt.batch);
        }

        // 每分片一个线程跑 run_throughput（单分片线程内部再起 distributor 线程）。
        // Options 里去掉绑核：分片线程不绑（--cpu/--cpu2 在此模式无意义）。
        Options shard_opt = opt;
        shard_opt.cpu  = -1;
        shard_opt.cpu2 = -1;
        shard_opt.quiet_diag = true;
        std::vector<ThroughputWindow> wins(nsh);
        std::vector<std::thread> threads;
        threads.reserve(nsh);
        for (std::size_t i = 0; i < nsh; ++i) {
            threads.emplace_back([&, i] {
                wins[i] = run_throughput(*segs[i], warms[i], timeds[i], shard_opt);
            });
        }
        for (std::thread& t : threads) {
            t.join();
        }

        // 聚合吞吐：总命令数 / (最晚结束 - 最早开始)。
        auto earliest = wins[0].begin;
        auto latest   = wins[0].end;
        double total_cmds = 0.0;
        for (std::size_t i = 0; i < nsh; ++i) {
            earliest = std::min(earliest, wins[i].begin);
            latest   = std::max(latest, wins[i].end);
            total_cmds += static_cast<double>(opt.count);
        }
        const double span_ns =
            std::chrono::duration<double, std::nano>(latest - earliest).count();
        const double mcmd = span_ns > 0.0 ? total_cmds * 1.0e3 / span_ns : 0.0;

        std::printf("  %s %d: aggregate=%.2f M cmd/s", warm ? "warmup" : "rep", r + 1, mcmd);
        for (std::size_t i = 0; i < nsh; ++i) {
            std::printf("  shard%u=%.2f", shards[i].cfg.shard_id, wins[i].mcmd);
        }
        std::printf("  (M cmd/s)\n");
        if (!warm) {
            agg.push_back(mcmd);
        }
    }

    std::vector<double> sorted = agg;
    std::sort(sorted.begin(), sorted.end());
    const double med = sorted[sorted.size() / 2];
    const auto mm = std::minmax_element(agg.begin(), agg.end());
    std::printf("\n=== cross-process throughput, ALL shards (%zu shards, %" PRIu64
                " commands/shard x %d reps) ===\n",
                nsh, opt.count, opt.reps);
    std::printf("aggregate throughput: %.2f M cmd/s  [min %.2f, max %.2f]\n", med, *mm.first,
                *mm.second);
    for (std::size_t i = 0; i < nsh; ++i) {
        SegmentControl& ctl = segs[i]->control();
        std::printf("  shard %u: commands=%" PRIu64 " events=%" PRIu64 " fills=%" PRIu64
                    " rejected=%" PRIu64 " stalls=%" PRIu64 " dropped=%" PRIu64 "\n",
                    shards[i].cfg.shard_id, ctl.commands.load(std::memory_order_relaxed),
                    ctl.events.load(std::memory_order_relaxed),
                    ctl.fills.load(std::memory_order_relaxed),
                    ctl.rejected.load(std::memory_order_relaxed),
                    ctl.stalls.load(std::memory_order_relaxed),
                    ctl.dropped.load(std::memory_order_relaxed));
    }
    if (opt.stop) {
        for (std::size_t i = 0; i < nsh; ++i) {
            segs[i]->control().stop.store(1, std::memory_order_release);
        }
        std::printf("requested all shard matchers to stop\n");
    } else {
        std::printf("matcher left running (pass --stop to stop it)\n");
    }
    return 0;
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

void usage() {
    std::fputs(
        "usage: zrm_xbench --config <path> [--instance <name>] [--shard <id>] [--all-shards]\n"
        "                  [--mode throughput|latency]\n"
        "                  [--count N] [--seed S] [--id-base N] [--batch N] [--wait-ms N]\n"
        "                  [--reps R] [--warmup-reps R] [--cpu N] [--cpu2 N] [--realtime]\n"
        "                  [--spin yield|pause|nothing] [--stop]\n"
        "\n"
        "Attaches to a running `zrmatch ... matcher` and drives it as sequencer+distributor.\n"
        "  --shard <id>   cluster config: attach to shard <id> (like zrmatch --shard)\n"
        "  --all-shards   cluster config: drive ALL shards concurrently (throughput mode only);\n"
        "                 per-shard and aggregate throughput are reported; --cpu/--cpu2 are\n"
        "                 ignored in this mode (threads are left unbound)\n"
        "  --reps     repeat R times (default 1); each rep uses fresh order ids\n"
        "  --warmup-reps  run R extra reps first and exclude them (removes cold-start ramp)\n"
        "  --cpu      pin the main (sequencer/latency) thread\n"
        "  --cpu2     pin the distributor thread (throughput mode only); must differ from --cpu\n"
        "  --realtime raise priority of the main and distributor threads (needs privilege)\n"
        "  --spin     空转策略: pause(_mm_pause,默认) / yield(让出) / nothing(纯忙等)\n"
        "  --id-base  first order id (default 1); use a fresh value to re-run against the\n"
        "             same long-running matcher, else ids collide with orders still in the book\n"
        "  --stop     ask the matcher(s) to stop when done (default: leave running)\n",
        stderr);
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
        std::uint64_t u = 0;

        if (a == "--help" || a == "-h") {
            usage();
            return 0;
        }
        if (a == "--config") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.config_path = v;
        } else if (a == "--instance") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.instance = v;
            opt.instance_given = true;
        } else if (a == "--shard") {
            if (!value(v) || !parse_u64(v, u) || u > 0xFFFFFFFFull) {
                usage();
                return 1;
            }
            opt.shard = static_cast<std::uint32_t>(u);
            opt.has_shard = true;
        } else if (a == "--all-shards") {
            opt.all_shards = true;
        } else if (a == "--mode") {
            if (!value(v)) {
                usage();
                return 1;
            }
            opt.mode = v;
        } else if (a == "--count") {
            if (!value(v) || !parse_u64(v, opt.count)) {
                usage();
                return 1;
            }
        } else if (a == "--seed") {
            if (!value(v) || !parse_u64(v, opt.seed)) {
                usage();
                return 1;
            }
        } else if (a == "--id-base") {
            if (!value(v) || !parse_u64(v, opt.id_base)) {
                usage();
                return 1;
            }
        } else if (a == "--batch") {
            if (!value(v) || !parse_u64(v, u) || u == 0 || u > 65536) {
                usage();
                return 1;
            }
            opt.batch = static_cast<std::uint32_t>(u);
        } else if (a == "--reps") {
            if (!value(v) || !parse_u64(v, u) || u == 0 || u > 1000) {
                usage();
                return 1;
            }
            opt.reps = static_cast<int>(u);
        } else if (a == "--warmup-reps") {
            if (!value(v) || !parse_u64(v, u) || u > 1000) {
                usage();
                return 1;
            }
            opt.warm_reps = static_cast<int>(u);
        } else if (a == "--wait-ms") {
            if (!value(v) || !parse_u64(v, u)) {
                usage();
                return 1;
            }
            opt.wait_ms = static_cast<std::uint32_t>(u);
        } else if (a == "--cpu") {
            if (!value(v) || !parse_u64(v, u) || u > 1024) {
                usage();
                return 1;
            }
            opt.cpu = static_cast<int>(u);
        } else if (a == "--cpu2") {
            if (!value(v) || !parse_u64(v, u) || u > 1024) {
                usage();
                return 1;
            }
            opt.cpu2 = static_cast<int>(u);
        } else if (a == "--realtime") {
            opt.realtime = true;
        } else if (a == "--spin") {
            if (!value(v)) {
                usage();
                return 1;
            }
            const std::string s = v;
            if (!zrm::bench::parse_spin(s, opt.spin)) {
                std::fprintf(stderr, "zrm_xbench: --spin must be yield|pause|nothing\n");
                return 1;
            }
        } else if (a == "--stop") {
            opt.stop = true;
        } else {
            std::fprintf(stderr, "zrm_xbench: unknown argument: %s\n", a.c_str());
            usage();
            return 1;
        }
    }

    if (opt.config_path.empty()) {
        usage();
        return 1;
    }
    if (opt.mode != "throughput" && opt.mode != "latency") {
        std::fprintf(stderr, "zrm_xbench: unknown mode: %s\n", opt.mode.c_str());
        return 1;
    }
    if (opt.count == 0) {
        std::fprintf(stderr, "zrm_xbench: --count must be > 0\n");
        return 1;
    }
    if (opt.cpu >= 0 && opt.cpu2 >= 0 && opt.cpu == opt.cpu2) {
        std::fprintf(stderr, "zrm_xbench: --cpu and --cpu2 must differ "
                             "(two spinning threads on one core starve each other)\n");
        return 1;
    }

    // 配置：单分片（symbols）或集群（shards）。集群配置下必须用 --shard 选一个分片，
    // 或用 --all-shards 并发压测全部分片（仅 throughput）。
    std::string err;
    bool is_cluster = false;
    if (!config_is_cluster(opt.config_path, is_cluster, err)) {
        std::fprintf(stderr, "zrm_xbench: %s\n", err.c_str());
        return 1;
    }
    ShardConfig cfg;
    std::vector<ShardEntry> shard_list;  // 仅 --all-shards 使用
    if (is_cluster) {
        ClusterConfig cluster;
        if (!load_cluster_config(opt.config_path, cluster, err)) {
            std::fprintf(stderr, "zrm_xbench: %s\n", err.c_str());
            return 1;
        }
        if (!opt.instance_given) {
            opt.instance = cluster.instance;
        }
        if (opt.all_shards) {
            if (opt.mode != "throughput") {
                std::fprintf(stderr, "zrm_xbench: --all-shards supports throughput mode only\n");
                return 1;
            }
            if (opt.has_shard) {
                std::fprintf(stderr, "zrm_xbench: --all-shards and --shard are mutually exclusive\n");
                return 1;
            }
            if (cluster.shards.empty()) {
                std::fprintf(stderr, "zrm_xbench: cluster config has no shards\n");
                return 1;
            }
            shard_list = cluster.shards;
        } else {
            if (!opt.has_shard) {
                std::fprintf(stderr,
                             "zrm_xbench: cluster config requires --shard <id> "
                             "(or --all-shards)\n");
                return 1;
            }
            if (!shard_config_of(cluster, opt.shard, cfg, err)) {
                std::fprintf(stderr, "zrm_xbench: %s\n", err.c_str());
                return 1;
            }
        }
    } else {
        if (opt.all_shards) {
            std::fprintf(stderr, "zrm_xbench: --all-shards needs a cluster config (\"shards\")\n");
            return 1;
        }
        if (opt.has_shard) {
            std::fprintf(stderr, "zrm_xbench: --shard is only valid with a cluster config\n");
            return 1;
        }
        if (!load_config(opt.config_path, cfg, err)) {
            std::fprintf(stderr, "zrm_xbench: %s\n", err.c_str());
            return 1;
        }
    }

    if (opt.all_shards) {
        return run_all_shards(shard_list, opt);
    }

    // 绑核与校准放在附着之前：计时必须在同一核上进行。
    if (opt.cpu >= 0) {
        if (!affinity::pin_current_thread(opt.cpu, err)) {
            std::fprintf(stderr, "zrm_xbench: pin to cpu %d failed: %s\n", opt.cpu, err.c_str());
            return 1;
        }
        std::printf("pinned main thread to cpu %d\n", opt.cpu);
    }
    if (opt.realtime) {
        if (!affinity::set_realtime_priority(err)) {
            std::fprintf(stderr, "zrm_xbench: realtime priority failed: %s\n", err.c_str());
        } else {
            std::printf("main thread: realtime priority set\n");
        }
    }
    TscClock::calibrate();
    std::printf("TSC calibrated: %.4f ns/tick (%.3f GHz)\n", TscClock::ns_per_tick(),
                1.0 / TscClock::ns_per_tick());

    Segment seg;
    if (!seg.attach(opt.instance, cfg, err)) {
        if (is_cluster) {
            std::fprintf(stderr,
                         "zrm_xbench: cannot attach: %s\n"
                         "  start the matcher first:\n"
                         "    zrmatch --config %s --shard %u matcher\n"
                         "  or start the whole cluster:\n"
                         "    zrmatch --config %s master\n",
                         err.c_str(), opt.config_path.c_str(), opt.shard,
                         opt.config_path.c_str());
        } else {
            std::fprintf(stderr,
                         "zrm_xbench: cannot attach: %s\n"
                         "  start the matcher first:\n"
                         "    zrmatch --config %s matcher\n",
                         err.c_str(), opt.config_path.c_str());
        }
        return 2;
    }
    std::printf("attached to segment: %s\n", seg.name().c_str());
    if (!wait_running(seg, opt.wait_ms)) {
        return 3;
    }

    // 预热流与计时流的订单号连续且不重叠（同一 GenState 顺序生成）。
    const std::uint64_t warm_n = opt.count / 10;
    demo::GenState g;
    g.rng = opt.seed;
    // 订单号从 id_base 起：对同一长驻 matcher 重复跑时，旧订单可能仍在簿里，
    // 若从 1 重新编号会撞上 kReasonDupOrderId，测出的就不是正常撮合了。
    g.next_id = opt.id_base == 0 ? 1 : opt.id_base;

    const char* spin_name = zrm::bench::spin_name(opt.spin);
    if (is_cluster) {
        std::printf("config: cluster shard=%u symbols=%zu count=%" PRIu64 " warmup=%" PRIu64
                    " seed=%" PRIu64 " mode=%s batch=%u reps=%d spin=%s\n",
                    opt.shard, cfg.symbols.size(), opt.count, warm_n, opt.seed, opt.mode.c_str(),
                    opt.batch, opt.reps, spin_name);
    } else {
        std::printf("config: symbols=%zu count=%" PRIu64 " warmup=%" PRIu64 " seed=%" PRIu64
                    " mode=%s batch=%u reps=%d spin=%s\n",
                    cfg.symbols.size(), opt.count, warm_n, opt.seed, opt.mode.c_str(), opt.batch,
                    opt.reps, spin_name);
    }

    SegmentControl& ctl = seg.control();
    const std::uint64_t cmd_before = ctl.commands.load(std::memory_order_relaxed);

    std::vector<double> tps;
    std::vector<Latency> lats;

    const int total_reps = opt.warm_reps + opt.reps;
    for (int r = 0; r < total_reps; ++r) {
        const bool warm = r < opt.warm_reps;
        // 每轮从 GenState 继续生成，订单号自然向后推进，轮次之间不会撞号。
        std::vector<OrderRequest> warm_cmds;
        warm_cmds.reserve(static_cast<std::size_t>(warm_n));
        for (std::uint64_t i = 0; i < warm_n; ++i) {
            warm_cmds.push_back(demo::make_command(g, cfg));
        }
        std::vector<OrderRequest> timed;
        timed.reserve(static_cast<std::size_t>(opt.count));
        for (std::uint64_t i = 0; i < opt.count; ++i) {
            timed.push_back(demo::make_command(g, cfg));
        }

        // 排空 match_out 里上一轮残留的事件，避免混进本轮的终态计数。
        drain_all(seg.match_out(), opt.batch);

        if (opt.mode == "throughput") {
            const double mcmd = run_throughput(seg, warm_cmds, timed, opt).mcmd;
            std::printf("  %s %d: %.2f M cmd/s\n", warm ? "warmup" : "rep", r + 1, mcmd);
            if (!warm) {
                tps.push_back(mcmd);
            }
        } else {
            const Latency l = run_latency(seg, warm_cmds, timed, opt);
            std::printf("  %s %d: p50=%.1f p90=%.1f p99=%.1f p99.9=%.1f max=%.1f ns\n",
                        warm ? "warmup" : "rep", r + 1, l.p50, l.p90, l.p99, l.p999, l.max);
            if (!warm) {
                lats.push_back(l);
            }
        }
    }

    // 汇总：吞吐取中位数 + [min, max]；延迟逐百分位取中位数 + [min, max]。
    if (opt.mode == "throughput") {
        std::vector<double> sorted = tps;
        std::sort(sorted.begin(), sorted.end());
        const double med = sorted[sorted.size() / 2];
        const auto mm = std::minmax_element(tps.begin(), tps.end());
        std::printf("\n=== cross-process throughput (sequencer -> matcher -> distributor) ===\n");
        std::printf("throughput: %.2f M cmd/s  [min %.2f, max %.2f]  (%" PRIu64
                    " commands x %d reps, batch=%u)\n",
                    med, *mm.first, *mm.second, opt.count, opt.reps, opt.batch);
    } else {
        auto med_of = [&](double Latency::*field) {
            std::vector<double> v;
            for (const Latency& l : lats) {
                v.push_back(l.*field);
            }
            std::sort(v.begin(), v.end());
            return v[v.size() / 2];
        };
        auto mm_of = [&](double Latency::*field) {
            std::vector<double> v;
            for (const Latency& l : lats) {
                v.push_back(l.*field);
            }
            const auto mm = std::minmax_element(v.begin(), v.end());
            return std::make_pair(*mm.first, *mm.second);
        };
        // min / max 是全局极值，各只有一个：取所有轮里的最小与最大，不再套范围。
        // 百分位是每轮各自的统计量，取中位数并给出轮间 [min-max]，反映轮间稳定性。
        const auto mn = mm_of(&Latency::min);
        const auto mx = mm_of(&Latency::max);
        std::printf("\n=== cross-process latency (push -> terminal report consumed) ===\n");
        std::printf("latency ns (%d reps): min=%.1f  p50=%.1f [%.1f-%.1f] "
                    "p90=%.1f [%.1f-%.1f] p99=%.1f [%.1f-%.1f] p99.9=%.1f [%.1f-%.1f]  max=%.1f\n",
                    opt.reps,
                    mn.first,
                    med_of(&Latency::p50), mm_of(&Latency::p50).first, mm_of(&Latency::p50).second,
                    med_of(&Latency::p90), mm_of(&Latency::p90).first, mm_of(&Latency::p90).second,
                    med_of(&Latency::p99), mm_of(&Latency::p99).first, mm_of(&Latency::p99).second,
                    med_of(&Latency::p999), mm_of(&Latency::p999).first, mm_of(&Latency::p999).second,
                    mx.second);
    }

    // 撮合进程发布的计数（可能略有滞后，仅作交叉核对）。
    std::printf("matcher counters: commands=%" PRIu64 " events=%" PRIu64 " fills=%" PRIu64
                " rejected=%" PRIu64 " stalls=%" PRIu64 " dropped=%" PRIu64 "\n",
                ctl.commands.load(std::memory_order_relaxed),
                ctl.events.load(std::memory_order_relaxed),
                ctl.fills.load(std::memory_order_relaxed),
                ctl.rejected.load(std::memory_order_relaxed),
                ctl.stalls.load(std::memory_order_relaxed),
                ctl.dropped.load(std::memory_order_relaxed));
    std::printf("commands processed this run: %" PRIu64 "\n",
                ctl.commands.load(std::memory_order_relaxed) - cmd_before);

    if (opt.stop) {
        ctl.stop.store(1, std::memory_order_release);
        std::printf("requested matcher stop\n");
    } else {
        std::printf("matcher left running (pass --stop to stop it)\n");
    }
    return 0;
}
