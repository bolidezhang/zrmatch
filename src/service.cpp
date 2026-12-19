// 三个角色的实现。冷路径（启动、统计、停机）用 zrlog；撮合热路径不碰日志。

#include "zrm/service.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// zrlog.h 在 Windows 上直接包含 <Windows.h>（不带 NOMINMAX）。
// 先定义 NOMINMAX，否则后面 zrm 头文件里的 std::min / std::max 会被宏展开而编译失败。
#if defined(_WIN32)
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
#endif

#include "zrlog.h"

#include "zrm/affinity.hpp"
#include "zrm/config.hpp"
#include "zrm/cpu.hpp"
#include "zrm/demo_gen.hpp"
#include "zrm/messages.hpp"
#include "zrm/process.hpp"
#include "zrm/ring_sink.hpp"
#include "zrm/rings.hpp"
#include "zrm/segment.hpp"
#include "zrm/shard.hpp"
#include "zrm/shm.hpp"
#include "zrm/types.hpp"

namespace zrm {
namespace {

std::atomic<bool> g_stop_requested{false};

void on_signal(int) {
    g_stop_requested.store(true, std::memory_order_relaxed);
}

void install_signal_handlers() {
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
}

const char* ev_kind_name(std::uint8_t k) {
    switch (static_cast<ReportKind>(k)) {
        case ReportKind::Accepted:       return "accepted";
        case ReportKind::Rejected:       return "rejected";
        case ReportKind::Fill:           return "fill";
        case ReportKind::Canceled:       return "canceled";
        case ReportKind::CancelRejected: return "cancel_rejected";
    }
    return "unknown";
}

// 绑核与优先级。失败只告警，不阻止启动（无权限时常见，尤其在容器/VM 里）。
// who 用 string_view：zrlog 禁止裸 const char* 参数。
void apply_pinning(int cpu, bool realtime, std::string_view who) {
    std::string err;
    if (cpu >= 0) {
        if (!affinity::pin_current_thread(cpu, err)) {
            ZRLOG_WARN("{}: pin to cpu {} failed: {}", who, cpu, std::string_view(err));
            std::fprintf(stderr, "zrmatch: %.*s: pin to cpu %d failed: %s\n",
                         static_cast<int>(who.size()), who.data(), cpu, err.c_str());
        } else {
            ZRLOG_INFO("{}: pinned to cpu {}", who, cpu);
        }
    }
    if (realtime) {
        if (!affinity::set_realtime_priority(err)) {
            ZRLOG_WARN("{}: set realtime priority failed: {}", who, std::string_view(err));
            std::fprintf(stderr, "zrmatch: %.*s: set realtime priority failed: %s\n",
                         static_cast<int>(who.size()), who.data(), err.c_str());
        } else {
            ZRLOG_INFO("{}: realtime priority set", who);
        }
    }
}

// 网关 / 发布端可能在撮合进程之前启动：等共享段出现再附着。
bool attach_waiting(Segment& seg, const ShardConfig& cfg, const std::string& instance,
                    std::uint32_t wait_ms, std::string& err) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    for (;;) {
        if (seg.attach(instance, cfg, err)) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// 把计数发布到共享控制块。冷路径：只在空闲或每 4096 批时调用。
template <class Sink, class ShardT>
void publish_counters(SegmentControl& ctl, const ShardT& shard, const Sink& sink) noexcept {
    const SinkCounters& c = sink.counters();
    ctl.commands.store(shard.commands(), std::memory_order_relaxed);
    ctl.events.store(c.events, std::memory_order_relaxed);
    ctl.fills.store(c.fills, std::memory_order_relaxed);
    ctl.rejected.store(c.rejected, std::memory_order_relaxed);
    ctl.stalls.store(sink.stalls(), std::memory_order_relaxed);
    ctl.dropped.store(sink.dropped(), std::memory_order_relaxed);
    ctl.heartbeat.fetch_add(1, std::memory_order_relaxed);
}

// ---------------------------------------------------------------- matcher

template <class ShardT, class Spin>
int match_loop(ShardT& shard, Segment& seg, const MatcherOptions& opt) {
    MatchIn& in = seg.match_in();
    SegmentControl& ctl = seg.control();
    RingSink<MatchOut, Spin> sink(seg.match_out(), StopToken{&g_stop_requested, &ctl.stop});

    const std::size_t batch_size = opt.batch == 0 ? 1 : opt.batch;
    const std::uint64_t stats_ticks = TscClock::ticks_for_ms(opt.stats_interval_ms);
    std::uint64_t next_stats = TscClock::now() + stats_ticks;
    std::uint64_t last_logged = 0;
    std::uint64_t idle_spins = 0;
    std::uint64_t batches = 0;

    while (true) {
        // 停止判断只做原子读，不做系统调用。
        // acquire：看到 stop != 0 时，网关在置 stop 之前写入 match_in 的命令都已可见。
        if (g_stop_requested.load(std::memory_order_relaxed) ||
            ctl.stop.load(std::memory_order_acquire) != 0) {
            break;
        }

        std::size_t n = 0;
        const OrderRequest* batch = in.front_bulk(batch_size, n);
        if (n != 0) {
            // 不读时钟：入环时间由请求的 ts_in 透传（网关打点），内核只做截断。
            for (std::size_t i = 0; i < n; ++i) {
                shard.process(batch[i], sink);
            }
            in.pop_bulk(n);
            sink.flush();
            // 热路径：每 4096 批才做一次低频任务。
            if ((++batches & 0xFFFu) != 0) {
                continue;
            }
        } else {
            Spin::hint();
            // 空闲时每 256 次自旋做一次低频任务。
            if ((++idle_spins & 0xFFu) != 0) {
                continue;
            }
        }

        publish_counters(ctl, shard, sink);
        if (opt.stats_interval_ms != 0) {
            const std::uint64_t now = TscClock::now();
            if (now >= next_stats) {
                if (shard.commands() != last_logged) {
                    const SinkCounters& c = sink.counters();
                    ZRLOG_INFO("stats: commands={} events={} fills={} rejected={} stalls={} dropped={}",
                               shard.commands(), c.events, c.fills, c.rejected, sink.stalls(),
                               sink.dropped());
                    last_logged = shard.commands();
                }
                next_stats = now + stats_ticks;
            }
        }
    }

    // 排空 match_in 中剩余的命令（网关置 stop 之前写入的都在其中）。
    // 此后只认进程级信号（再次 Ctrl+C）：对端的 stop 已消费过，不能再用来丢事件。
    sink.set_stop(StopToken{&g_stop_requested, nullptr});
    while (true) {
        std::size_t n = 0;
        const OrderRequest* batch = in.front_bulk(batch_size, n);
        if (n == 0) {
            break;
        }
        for (std::size_t i = 0; i < n; ++i) {
            shard.process(batch[i], sink);
        }
        in.pop_bulk(n);
        sink.flush();
    }

    publish_counters(ctl, shard, sink);
    const SinkCounters& c = sink.counters();
    ZRLOG_INFO("stopped: commands={} events={} fills={} rejected={} stalls={} dropped={}",
               shard.commands(), c.events, c.fills, c.rejected, sink.stalls(), sink.dropped());
    if (sink.dropped() != 0) {
        ZRLOG_WARN("{} events were dropped while stopping (match_out full)", sink.dropped());
    }
    return 0;
}

// ---------------------------------------------------------------- sequencer

template <class Spin>
int sequencer_loop(Segment& seg, const ShardConfig& cfg, const SequencerOptions& opt) {
    MatchIn& in = seg.match_in();
    SegmentControl& ctl = seg.control();

    // 等撮合进程就绪（冷路径：轮询 + 睡眠）。
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(opt.ready_wait_ms);
    while (true) {
        const std::uint32_t st = ctl.state.load(std::memory_order_acquire);
        if (st == kStateRunning) {
            break;
        }
        if (st == kStateStopped) {
            ZRLOG_ERROR("matcher is not running (state=stopped)");
            return 3;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ZRLOG_ERROR("matcher not ready after {} ms", opt.ready_wait_ms);
            return 3;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    demo::GenState g;
    g.rng = opt.seed;
    std::uint64_t stalls = 0;
    const std::uint64_t t0 = TscClock::now();
    for (std::uint64_t i = 0; i < opt.count; ++i) {
        const OrderRequest c = demo::make_command(g, cfg);
        while (!in.try_push_value(c)) {
            // 背压：match_in 满。网关限流（这里是自旋等待）。
            ++stalls;
            if (g_stop_requested.load(std::memory_order_relaxed) ||
                ctl.state.load(std::memory_order_acquire) == kStateStopped) {
                ZRLOG_ERROR("interrupted while sending (sent={})", i);
                return 3;
            }
            Spin::hint();
        }
    }
    const std::uint64_t t1 = TscClock::now();
    const double total_ns = static_cast<double>(t1 - t0) * TscClock::ns_per_tick();
    const double ns_per_cmd =
        (opt.count != 0) ? total_ns / static_cast<double>(opt.count) : 0.0;
    ZRLOG_INFO("sent {} commands, stalls={}, {:.1f} ns/cmd", opt.count, stalls, ns_per_cmd);
    std::printf("sequencer: sent %" PRIu64 " commands, stalls=%" PRIu64 ", %.1f ns/cmd\n",
                opt.count, stalls, ns_per_cmd);

    if (!opt.keep_running) {
        // release：撮合进程看到 stop 时，本进程此前写入 match_in 的命令都已可见。
        ctl.stop.store(1, std::memory_order_release);
    }
    return 0;
}

// ---------------------------------------------------------------- distributor

template <class Spin>
int distributor_loop(Segment& seg, const DistributorOptions& opt) {
    MatchOut& out = seg.match_out();
    SegmentControl& ctl = seg.control();

    std::ofstream dump;
    if (!opt.dump_file.empty()) {
        dump.open(opt.dump_file, std::ios::binary | std::ios::trunc);
        if (!dump) {
            ZRLOG_ERROR("cannot open dump file: {}", std::string_view(opt.dump_file));
            return 1;
        }
        // 事件字段表头。symbol 从 trade_id.symbol 取，不再单列。
        dump << "kind,symbol,order_id,order_user,maker_id,maker_user,price,qty,"
                "trade_seq,trade_epoch,trade_symbol,reason,state,tsc\n";
    }

    const std::size_t batch_size = opt.batch == 0 ? 1 : opt.batch;
    const std::uint64_t idle_ticks = TscClock::ticks_for_ms(opt.timeout_ms);
    std::uint64_t deadline = TscClock::now() + idle_ticks;
    // 事件按 ReportKind 计数：Accepted, Rejected, Fill, Canceled, CancelRejected。
    constexpr std::size_t kKindCount = 5;
    static_assert(static_cast<std::size_t>(ReportKind::CancelRejected) == kKindCount - 1,
                  "ReportKind and the counts array are out of sync");
    std::uint64_t counts[kKindCount] = {0, 0, 0, 0, 0};
    std::uint64_t volume = 0;
    std::uint64_t idle_spins = 0;
    bool stopped = false;
    char line[256];

    while (true) {
        std::size_t n = 0;
        const ExecutionReport* batch = out.front_bulk(batch_size, n);
        if (n != 0) {
            // 事件只带 TSC 低 32 位，用当前 TSC 补高位还原完整计数。
            // 必须在 2^31 个计数内完成（3GHz 下约 0.7 秒），否则无法判断属于哪一圈。
            const std::uint64_t now_tsc = TscClock::now();
            for (std::size_t i = 0; i < n; ++i) {
                const ExecutionReport& e = batch[i];
                if (e.kind < kKindCount) {
                    ++counts[e.kind];
                }
                if (e.kind == static_cast<std::uint8_t>(ReportKind::Fill)) {
                    volume += static_cast<std::uint64_t>(e.qty);
                }
                if (dump.is_open()) {
                    // symbol 从 trade_id 取；非成交回报的 trade_id 全 0，symbol 也为 0。
                    const std::uint64_t ts =
                        TscClock::reconstruct(e.ts_in, now_tsc);
                    const int len = std::snprintf(
                        line, sizeof(line),
                        "%s,%u,%" PRIu64 ",%u,%" PRIu64 ",%u,%" PRId64 ",%" PRId64
                        ",%" PRIu64 ",%u,%u,%u,%u,%" PRIu64 "\n",
                        ev_kind_name(e.kind), static_cast<unsigned>(e.trade_id.symbol),
                        e.order_id, static_cast<unsigned>(e.order_user), e.maker_id,
                        static_cast<unsigned>(e.maker_user), e.price, e.qty, e.trade_id.seq,
                        static_cast<unsigned>(e.trade_id.epoch),
                        static_cast<unsigned>(e.trade_id.symbol),
                        static_cast<unsigned>(e.reason), static_cast<unsigned>(e.state), ts);
                    if (len > 0) {
                        dump.write(line, len);
                    }
                }
            }
            out.pop_bulk(n);
            deadline = TscClock::now() + idle_ticks;
            continue;
        }

        // 环空。撮合进程已退出时，它退出前提交的事件此时都已可见
        // （state 用 release 写、此处用 acquire 读）；再取一轮仍为空才算读完。
        if (stopped) {
            break;
        }
        if (ctl.state.load(std::memory_order_acquire) == kStateStopped) {
            stopped = true;
            continue;
        }

        Spin::hint();
        ++idle_spins;
        if ((idle_spins & 0xFFu) == 0 && TscClock::now() >= deadline) {
            ZRLOG_ERROR("no events for {} ms while matcher is still running", opt.timeout_ms);
            return 4;
        }
    }

    dump.flush();
    const std::uint64_t total = counts[0] + counts[1] + counts[2] + counts[3] + counts[4];
    ZRLOG_INFO("received events={} accepted={} rejected={} fills={} canceled={} cancel_rejected={} volume={}",
               total, counts[0], counts[1], counts[2], counts[3], counts[4], volume);
    std::printf("distributor: events=%" PRIu64 " accepted=%" PRIu64 " rejected=%" PRIu64
                " fills=%" PRIu64 " canceled=%" PRIu64 " cancel_rejected=%" PRIu64
                " volume=%" PRIu64 "\n",
                total, counts[0], counts[1], counts[2], counts[3], counts[4], volume);
    return 0;
}

}  // namespace

// ---------------------------------------------------------------- 入口

int run_matcher(const ShardConfig& cfg, const MatcherOptions& opt) {
    install_signal_handlers();
    TscClock::calibrate();

    // 绑核必须早于建簿：让首次触页与后续热路径都在同一个核上。
    apply_pinning(opt.cpu, opt.realtime, "matcher");

    Segment seg;
    std::string err;
    if (!seg.create(opt.instance, cfg, err)) {
        ZRLOG_ERROR("create segment failed: {}", std::string_view(err));
        std::fprintf(stderr, "zrmatch: %s\n", err.c_str());
        return 2;
    }

    // 冷路径：建簿（分配并写触池、索引、价格梯）。
    // 配置未显式给容量 → DefaultShard（编译期内联存储，零额外间接）；
    // 显式给了 order_pool_capacity / index_capacity → RuntimeShard（堆上运行时容量）。
    const int rc = with_shard(cfg, [&](auto& shard) {
        seg.control().state.store(kStateRunning, std::memory_order_release);
        ZRLOG_INFO("matcher started: instance={} shard={} symbols={} pool_cap={} index_cap={} segment={} bytes={}",
                   opt.instance, cfg.shard_id, cfg.symbols.size(), shard.pool().capacity(),
                   effective_index_capacity(cfg), seg.name(), Segment::kSegmentBytes);
        return opt.yield_spin ? match_loop<decltype(shard), SpinYield>(shard, seg, opt)
                              : match_loop<decltype(shard), SpinPause>(shard, seg, opt);
    });

    seg.control().exit_code.store(static_cast<std::uint32_t>(rc), std::memory_order_relaxed);
    seg.control().state.store(kStateStopped, std::memory_order_release);
    // 段保留给发布端读完 match_out；POSIX 上用 `zrmatch clean` 清理。
    seg.close();
    return rc;
}

int run_sequencer(const ShardConfig& cfg, const SequencerOptions& opt) {
    install_signal_handlers();
    TscClock::calibrate();
    apply_pinning(opt.cpu, false, "sequencer");

    Segment seg;
    std::string err;
    if (!attach_waiting(seg, cfg, opt.instance, opt.ready_wait_ms, err)) {
        ZRLOG_ERROR("attach failed: {}", std::string_view(err));
        std::fprintf(stderr, "zrmatch: %s\n", err.c_str());
        return 2;
    }
    const int rc = opt.yield_spin ? sequencer_loop<SpinYield>(seg, cfg, opt)
                                  : sequencer_loop<SpinPause>(seg, cfg, opt);
    seg.close();
    return rc;
}

int run_distributor(const ShardConfig& cfg, const DistributorOptions& opt) {
    install_signal_handlers();
    TscClock::calibrate();
    apply_pinning(opt.cpu, false, "distributor");

    Segment seg;
    std::string err;
    if (!attach_waiting(seg, cfg, opt.instance, 5000, err)) {
        ZRLOG_ERROR("attach failed: {}", std::string_view(err));
        std::fprintf(stderr, "zrmatch: %s\n", err.c_str());
        return 2;
    }
    const int rc = opt.yield_spin ? distributor_loop<SpinYield>(seg, opt)
                                  : distributor_loop<SpinPause>(seg, opt);
    seg.close();
    return rc;
}

int run_clean(const ShardConfig& cfg, const std::string& instance) {
    if (!shm::valid_instance(instance)) {
        std::fprintf(stderr, "zrmatch: invalid instance name\n");
        return 1;
    }
    shm::destroy(shm::segment_name(instance, cfg.shard_id));
    std::printf("clean: removed segment %s\n", shm::segment_name(instance, cfg.shard_id).c_str());
    return 0;
}

int run_demo(const ShardConfig& cfg, const DemoOptions& opt) {
    std::string err;
    proc::Child matcher;
    proc::Child distributor;
    const std::vector<std::string> base = {"--config", opt.config_path, "--instance", opt.instance};
    std::vector<std::string> base_all = base;
    if (!opt.log_dir.empty()) {
        base_all.push_back("--log-dir");
        base_all.push_back(opt.log_dir);
    }
    std::vector<std::string> args = base_all;
    args.push_back("matcher");
    args.push_back("--stats-interval-ms");
    args.push_back("1000");
    if (opt.matcher_cpu >= 0) {
        args.push_back("--cpu");
        args.push_back(std::to_string(opt.matcher_cpu));
    }
    if (opt.realtime) {
        args.push_back("--realtime");
    }
    if (!proc::spawn_self(args, matcher, err)) {
        std::fprintf(stderr, "zrmatch: spawn matcher failed: %s\n", err.c_str());
        return 2;
    }
    args = base_all;
    args.push_back("distributor");
    args.push_back("--timeout-ms");
    args.push_back("30000");
    if (!opt.dump_file.empty()) {
        args.push_back("--dump");
        args.push_back(opt.dump_file);
    }
    if (opt.distributor_cpu >= 0) {
        args.push_back("--cpu");
        args.push_back(std::to_string(opt.distributor_cpu));
    }
    if (!proc::spawn_self(args, distributor, err)) {
        std::fprintf(stderr, "zrmatch: spawn distributor failed: %s\n", err.c_str());
        proc::kill(matcher);
        return 2;
    }

    SequencerOptions gopt;
    gopt.instance = opt.instance;
    gopt.count    = opt.count;
    gopt.seed     = opt.seed;    // sequencer 与 matcher 会互相自旋等待对方推进环；绑到同一个核会互相饿死。
    // 因此 sequencer 默认不绑，只有显式给出 --sequencer-cpu 才绑，且校验不与 matcher 冲突。
    if (opt.sequencer_cpu >= 0) {
        if (opt.sequencer_cpu == opt.matcher_cpu) {
            std::fprintf(stderr,
                         "zrmatch: --sequencer-cpu must differ from --matcher-cpu "
                         "(two spinning peers on one core starve each other)\n");
            proc::kill(distributor);
            proc::kill(matcher);
            return 1;
        }
        gopt.cpu = opt.sequencer_cpu;
    }
    const int grc = run_sequencer(cfg, gopt);

    int prc = -1;
    int mrc = -1;
    if (grc == 0) {
        prc = proc::wait(distributor, 60000);
        mrc = proc::wait(matcher, 60000);
    }
    if (grc != 0 || prc != 0 || mrc != 0) {
        proc::kill(distributor);
        proc::kill(matcher);
        std::fprintf(stderr, "zrmatch: demo failed (sequencer=%d distributor=%d matcher=%d)\n",
                     grc, prc, mrc);
        return 2;
    }
    std::printf("demo: ok\n");
    return 0;
}

// ---------------------------------------------------------------- master

// 多分片 supervisor（nginx main/worker 模型）：
//   - 每个分片是一个独立的 matcher 子进程，段名 zrm_<instance>_shard<id>；
//   - master 只负责拉起、看护、崩溃重启、优雅停机，不碰共享段数据面；
//   - 子进程用 `--shard <id>` 读同一份集群配置里的第 id 个分片。
namespace {

// 每个分片的运行状态。
struct ShardWorker {
    std::uint32_t shard_id = 0;
    int           cpu      = -1;
    proc::Child   child;
    int           restarts = 0;       // 已重启次数（退避用）
    bool          alive    = false;
    std::uint64_t last_start_ms = 0;  // 上次启动时刻（steady_clock 毫秒）
};

std::uint64_t steady_ms() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// 拉起一个分片的 matcher 子进程。
bool start_worker(ShardWorker& w, const MasterOptions& opt, std::string& err) {
    std::vector<std::string> args = {"--config", opt.config_path};
    if (!opt.instance.empty()) {
        args.push_back("--instance");
        args.push_back(opt.instance);
    }
    if (!opt.log_dir.empty()) {
        args.push_back("--log-dir");
        args.push_back(opt.log_dir);
    }
    args.push_back("--shard");
    args.push_back(std::to_string(w.shard_id));
    args.push_back("matcher");
    args.push_back("--stats-interval-ms");
    args.push_back("1000");
    if (w.cpu >= 0) {
        args.push_back("--cpu");
        args.push_back(std::to_string(w.cpu));
    }
    if (opt.realtime) {
        args.push_back("--realtime");
    }
    if (opt.yield_spin) {
        args.push_back("--yield");
    }
    if (!proc::spawn_self(args, w.child, err)) {
        return false;
    }
    w.alive = true;
    w.last_start_ms = steady_ms();
    return true;
}

// 向所有分片请求停机：写各段的 ctl.stop（段由 matcher 创建，master 只映射）。
// 这里不直接碰共享段——由子进程响应 master 的信号（Ctrl+C / SIGTERM）自行退出；
// 但子进程没有跨进程信号机制，所以由 master 通过段控制块的 stop 字段通知。
void request_stop_all(const ClusterConfig& cluster, const std::string& instance) {
    for (const ShardEntry& e : cluster.shards) {
        Segment seg;
        std::string err;
        if (seg.attach(instance, e.cfg, err)) {
            seg.control().stop.store(1, std::memory_order_release);
            seg.close();
        }
    }
}

}  // namespace

int run_master(const ClusterConfig& cluster, const MasterOptions& opt) {
    install_signal_handlers();
    std::string err;

    // 1) 预检：每个分片的共享段不能已存在（否则 matcher 创建会失败）。
    //    不做强清理（避免误删他人正在用的段），由用户 `zrmatch clean` 处理。
    for (const ShardEntry& e : cluster.shards) {
        Segment probe;
        if (probe.attach(opt.instance, e.cfg, err)) {
            probe.close();
            std::fprintf(stderr,
                         "zrmatch: master: segment for shard %u already exists "
                         "(run `zrmatch clean` first)\n",
                         e.cfg.shard_id);
            return 2;
        }
    }

    // 2) 拉起所有分片。
    std::vector<ShardWorker> workers;
    workers.reserve(cluster.shards.size());
    for (const ShardEntry& e : cluster.shards) {
        ShardWorker w;
        w.shard_id = e.cfg.shard_id;
        w.cpu      = e.cpu;
        workers.push_back(w);
    }
    for (ShardWorker& w : workers) {
        if (!start_worker(w, opt, err)) {
            std::fprintf(stderr, "zrmatch: master: spawn shard %u failed: %s\n", w.shard_id,
                         err.c_str());
            for (ShardWorker& x : workers) {
                if (x.alive) {
                    proc::kill(x.child);
                    x.alive = false;
                }
            }
            return 2;
        }
        if (w.cpu >= 0) {
            std::printf("master: started shard %u (cpu %d)\n", w.shard_id, w.cpu);
        } else {
            std::printf("master: started shard %u (unbound)\n", w.shard_id);
        }
    }

    // 3) 看护循环：轮询子进程；意外退出则退避重启（1s/2s/4s... 封顶 30s）。
    //    收到停止信号 → 请求所有分片停机 → 等排空 → 超时强杀。
    constexpr std::uint64_t kMaxBackoffMs = 30000;
    const std::uint64_t run_deadline =
        opt.run_ms != 0 ? steady_ms() + opt.run_ms : UINT64_MAX;
    while (g_stop_requested.load(std::memory_order_relaxed) == false &&
           steady_ms() < run_deadline) {
        bool any_alive = false;
        for (ShardWorker& w : workers) {
            if (!w.alive) {
                // 退避：距上次启动不足 backoff 就跳过本轮。
                const std::uint64_t backoff =
                    std::min<std::uint64_t>(kMaxBackoffMs, 1000ull << std::min(w.restarts, 5));
                if (steady_ms() - w.last_start_ms < backoff) {
                    any_alive = true;  // 还在等退避，别退出
                    continue;
                }
                if (start_worker(w, opt, err)) {
                    ++w.restarts;
                    std::printf("master: restarted shard %u (attempt %d)\n", w.shard_id,
                                w.restarts);
                    any_alive = true;
                } else {
                    std::fprintf(stderr, "zrmatch: master: restart shard %u failed: %s\n",
                                 w.shard_id, err.c_str());
                    w.last_start_ms = steady_ms();
                    any_alive = true;
                }
                continue;
            }
            int code = 0;
            if (proc::try_wait(w.child, code)) {
                w.alive = false;
                std::printf("master: shard %u exited (code=%d)\n", w.shard_id, code);
            } else {
                any_alive = true;
            }
        }
        if (!any_alive) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    // 4) 优雅停机：通知所有分片 stop，等排空，超时强杀。
    std::printf("master: stopping %zu shard(s)\n", workers.size());
    request_stop_all(cluster, opt.instance);
    const std::uint64_t deadline = steady_ms() + opt.stop_timeout_ms;
    for (ShardWorker& w : workers) {
        if (!w.alive) {
            continue;
        }
        int code = 0;
        while (steady_ms() < deadline) {
            if (proc::try_wait(w.child, code)) {
                w.alive = false;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (w.alive) {
            std::fprintf(stderr, "zrmatch: master: shard %u did not stop in %u ms, killing\n",
                         w.shard_id, opt.stop_timeout_ms);
            proc::kill(w.child);
            w.alive = false;
        }
    }
    std::printf("master: all shards stopped\n");
    return 0;
}

}  // namespace zrm
