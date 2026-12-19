// zrmatch：单进程单线程单分片的撮合服务。
//
//   zrmatch --config config/shard0.json matcher     撮合服务（创建共享段，循环撮合）
//   zrmatch --config config/shard0.json sequencer   定序：向 match_in 写命令
//   zrmatch --config config/shard0.json distributor 分发：从 match_out 读事件
//   zrmatch --config config/shard0.json demo        拉起 matcher + distributor，本进程发命令
//   zrmatch --config config/shard0.json clean       清理残留的共享段
//
// 三个角色是独立进程，通过共享内存里的两个 SPSC 环（match_in / match_out）通信。

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

#if defined(_WIN32)
    #define WIN32_LEAN_AND_MEAN
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#endif

#include "zrlog.h"

#include "zrm/affinity.hpp"
#include "zrm/config.hpp"
#include "zrm/process.hpp"
#include "zrm/service.hpp"

namespace {

void usage() {
    std::fputs(
        "usage: zrmatch --config <path> [--instance <name>] <role> [options]\n"
        "\n"
        "roles:\n"
        "  matcher      run the matching service (creates the shared segment)\n"
        "  sequencer    order sequencing: write commands into match_in\n"
        "  distributor  distribution: read events from match_out\n"
        "  demo         spawn matcher + distributor, then send commands\n"
        "  master       multi-shard supervisor: spawn one matcher per shard, watch, restart\n"
        "  clean        remove a leftover shared segment\n"
        "\n"
        "common:\n"
        "  --instance <name>          segment name suffix (default: default)\n"
        "  --shard <id>               select shard <id> from a cluster config\n"
        "                             (required for matcher/sequencer/distributor/clean\n"
        "                              when the config has \"shards\")\n"
        "  --yield                    spin with yield instead of pause (oversubscribed / VM)\n"
        "  --cpu <n>                  pin this thread to logical cpu n (default: unbound)\n"
        "  --realtime                 raise thread priority (needs permission)\n"
        "  --cpus                     list logical cpus and whether each is a P-core\n"
        "  --log-dir <dir>            directory for zrmatch_<role>.log (default: logs/)\n"
        "\n"
        "matcher:     --stats-interval-ms <n>  --batch <n>\n"
        "sequencer:   --count <n>  --seed <n>  --batch <n>  --ready-wait-ms <n>  --keep-running\n"
        "distributor: --dump <file>  --batch <n>  --timeout-ms <n>\n"
        "demo:        --count <n>  --seed <n>  --matcher-cpu <n>  --distributor-cpu <n>\n"
        "             --sequencer-cpu <n> (must differ from --matcher-cpu)\n"
        "master:      --stop-timeout-ms <n>  --run-ms <n>\n",
        stderr);
}

// 解析无符号整数；失败返回 false。
bool parse_u64(const char* s, std::uint64_t& out) {
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s, &end, 10);
    if (end == s || *end != '\0') {
        return false;
    }
    out = static_cast<std::uint64_t>(v);
    return true;
}

bool parse_u32(const char* s, std::uint32_t& out) {
    std::uint64_t v = 0;
    if (!parse_u64(s, v) || v > 0xFFFFFFFFull) {
        return false;
    }
    out = static_cast<std::uint32_t>(v);
    return true;
}

// 解析核号（非负整数）；失败返回 false。
bool parse_cpu(const char* s, int& out) {
    std::uint64_t v = 0;
    if (!parse_u64(s, v) || v > 1024) {
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

// 列出逻辑核与 P/E 分类，便于用户选 --cpu。
void list_cpus() {
    const std::vector<zrm::affinity::CpuInfo> cs = zrm::affinity::cpus();
    std::printf("%-6s %s\n", "cpu", "kind");
    for (const auto& c : cs) {
        std::printf("%-6u %s\n", c.index, c.performance ? "P" : "E");
    }
    std::printf("\nsuggested --cpu for matcher: %d\n",
                zrm::affinity::preferred_performance_core());
}

#if defined(_WIN32)
// zrlog 在 Windows 上只注册 std::signal；硬件访问违例走 SEH，需要自己装过滤器。
// 崩溃时让后台线程把已入队的日志抢救落盘，再转交原处理器。
LONG WINAPI unhandled_filter(PEXCEPTION_POINTERS) {
    zrlog::NanoLogger::instance().emergency_flush();
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

// 日志目录：不存在则创建；创建失败退回当前目录（不让日志目录问题阻断服务）。
// 返回空串表示写当前目录。
std::string prepare_log_dir(const std::string& dir) {
    if (dir.empty() || dir == ".") {
        return {};
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        std::fprintf(stderr,
                     "zrmatch: cannot create log dir '%s': %s (logging to current directory)\n",
                     dir.c_str(), ec.message().c_str());
        return {};
    }
    return dir;
}

void init_logging(const std::string& role, const std::string& log_dir) {
#if !defined(_WIN32)
    zrlog::install_crash_handler();
#else
    SetUnhandledExceptionFilter(unhandled_filter);
#endif
    zrlog::Config lc;
    lc.appender = zrlog::AppenderType::RotatingFile;
    // 每个角色一个文件：三个进程同时写同一个滚动文件会互相抢轮转。
    const std::string dir = prepare_log_dir(log_dir);
    lc.filename           = dir.empty() ? ("zrmatch_" + role + ".log")
                                        : (dir + "/zrmatch_" + role + ".log");
    lc.level              = zrlog::LogLevel::INFO;
    lc.buffer_full_policy = zrlog::BufferFullPolicy::Discard;  // 前端永不阻塞
    ZRLOG_INIT_CONF(lc);
}

}  // namespace

int main(int argc, char** argv) {
    zrm::proc::set_self_path(argc > 0 ? argv[0] : nullptr);

    std::string config_path;
    std::string role;
    std::string instance_override;  // --instance 显式给出时覆盖集群配置里的 instance
    std::uint32_t shard_sel = 0;
    bool has_shard = false;
    std::string log_dir = "logs";  // --log-dir 覆盖；默认写到 logs/
    zrm::MatcherOptions     mopt;
    zrm::SequencerOptions   sopt;
    zrm::DistributorOptions dopt;
    zrm::DemoOptions        demo_opt;
    zrm::MasterOptions      master_opt;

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
        }
        if (a == "--cpus") {
            list_cpus();
            return 0;
        }
        if (a == "--config") {
            if (!value(v)) {
                usage();
                return 1;
            }
            config_path = v;
        } else if (a == "--log-dir") {
            if (!value(v)) {
                usage();
                return 1;
            }
            log_dir = v;
        } else if (a == "--cpu") {
            int cpu = -1;
            if (!value(v) || !parse_cpu(v, cpu)) {
                usage();
                return 1;
            }
            mopt.cpu = sopt.cpu = dopt.cpu = cpu;
        } else if (a == "--realtime") {
            mopt.realtime = true;
            demo_opt.realtime = true;
            master_opt.realtime = true;
        } else if (a == "--matcher-cpu") {
            int cpu = -1;
            if (!value(v) || !parse_cpu(v, cpu)) {
                usage();
                return 1;
            }
            demo_opt.matcher_cpu = cpu;
        } else if (a == "--distributor-cpu") {
            int cpu = -1;
            if (!value(v) || !parse_cpu(v, cpu)) {
                usage();
                return 1;
            }
            demo_opt.distributor_cpu = cpu;
        } else if (a == "--sequencer-cpu") {
            int cpu = -1;
            if (!value(v) || !parse_cpu(v, cpu)) {
                usage();
                return 1;
            }
            demo_opt.sequencer_cpu = cpu;
        } else if (a == "--instance") {
            if (!value(v)) {
                usage();
                return 1;
            }
            instance_override = v;
            mopt.instance = sopt.instance = dopt.instance = demo_opt.instance = v;
        } else if (a == "--shard") {
            std::uint32_t s = 0;
            if (!value(v) || !parse_u32(v, s)) {
                usage();
                return 1;
            }
            shard_sel = s;
            has_shard = true;
        } else if (a == "--stop-timeout-ms") {
            if (!value(v) || !parse_u32(v, master_opt.stop_timeout_ms)) {
                usage();
                return 1;
            }
        } else if (a == "--run-ms") {
            if (!value(v) || !parse_u32(v, master_opt.run_ms)) {
                usage();
                return 1;
            }
        } else if (a == "--yield") {
            mopt.yield_spin = sopt.yield_spin = dopt.yield_spin = true;
            master_opt.yield_spin = true;
        } else if (a == "--stats-interval-ms") {
            if (!value(v) || !parse_u32(v, mopt.stats_interval_ms)) {
                usage();
                return 1;
            }
        } else if (a == "--count") {
            if (!value(v) || !parse_u64(v, sopt.count)) {
                usage();
                return 1;
            }
            demo_opt.count = sopt.count;
        } else if (a == "--seed") {
            if (!value(v) || !parse_u64(v, sopt.seed)) {
                usage();
                return 1;
            }
            demo_opt.seed = sopt.seed;
        } else if (a == "--ready-wait-ms") {
            if (!value(v) || !parse_u32(v, sopt.ready_wait_ms)) {
                usage();
                return 1;
            }
        } else if (a == "--keep-running") {
            sopt.keep_running = true;
        } else if (a == "--dump") {
            if (!value(v)) {
                usage();
                return 1;
            }
            dopt.dump_file = v;
            demo_opt.dump_file = v;  // demo 会把它转交给 distributor 子进程
        } else if (a == "--timeout-ms") {
            if (!value(v) || !parse_u32(v, dopt.timeout_ms)) {
                usage();
                return 1;
            }
        } else if (a == "--batch") {
            std::uint32_t b = 0;
            if (!value(v) || !parse_u32(v, b)) {
                usage();
                return 1;
            }
            mopt.batch = sopt.batch = dopt.batch = b;
        } else if (!a.empty() && a[0] != '-' && role.empty()) {
            role = a;
        } else {
            std::fprintf(stderr, "zrmatch: unknown argument: %s\n", a.c_str());
            usage();
            return 1;
        }
    }

    if (role.empty() || config_path.empty()) {
        usage();
        return 1;
    }
    if (role != "matcher" && role != "sequencer" && role != "distributor" && role != "demo" &&
        role != "clean" && role != "master") {
        std::fprintf(stderr, "zrmatch: unknown role: %s\n", role.c_str());
        usage();
        return 1;
    }

    // 配置可以是单分片（"symbols"）或集群（"shards"）。
    std::string err;
    bool is_cluster = false;
    if (!zrm::config_is_cluster(config_path, is_cluster, err)) {
        std::fprintf(stderr, "zrmatch: %s\n", err.c_str());
        return 1;
    }

    int rc = 1;
    if (role == "master") {
        zrm::ClusterConfig cluster;
        if (!zrm::load_cluster_config(config_path, cluster, err)) {
            std::fprintf(stderr, "zrmatch: %s\n", err.c_str());
            return 1;
        }
        master_opt.config_path = config_path;
        // --instance 显式给出时覆盖集群配置里的 instance。
        master_opt.instance = instance_override.empty() ? cluster.instance : instance_override;
        master_opt.log_dir  = log_dir;
        init_logging(role, log_dir);
        rc = zrm::run_master(cluster, master_opt);
        ZRLOG_FINI();
        return rc;
    }

    zrm::ShardConfig cfg;
    if (is_cluster) {
        zrm::ClusterConfig cluster;
        if (!zrm::load_cluster_config(config_path, cluster, err)) {
            std::fprintf(stderr, "zrmatch: %s\n", err.c_str());
            return 1;
        }
        if (instance_override.empty()) {
            mopt.instance = sopt.instance = dopt.instance = cluster.instance;
            demo_opt.instance = cluster.instance;
        }
        if (role == "clean") {
            init_logging(role, log_dir);
            int r = 0;
            if (has_shard) {
                // 指定了 --shard：只清该分片。
                zrm::ShardConfig sc;
                if (!zrm::shard_config_of(cluster, shard_sel, sc, err)) {
                    std::fprintf(stderr, "zrmatch: %s\n", err.c_str());
                    ZRLOG_FINI();
                    return 1;
                }
                r = zrm::run_clean(sc, mopt.instance);
            } else {
                // 未指定 --shard：清理所有分片的段。
                for (const zrm::ShardEntry& e : cluster.shards) {
                    if (zrm::run_clean(e.cfg, mopt.instance) != 0) {
                        r = 1;
                    }
                }
            }
            ZRLOG_FINI();
            return r;
        }
        // 其余角色：按 --shard 选出本进程负责的那个分片。
        if (!has_shard) {
            std::fprintf(stderr,
                         "zrmatch: cluster config requires --shard <id> for role '%s'\n",
                         role.c_str());
            return 1;
        }
        if (!zrm::shard_config_of(cluster, shard_sel, cfg, err)) {
            std::fprintf(stderr, "zrmatch: %s\n", err.c_str());
            return 1;
        }
    } else {
        if (!zrm::load_config(config_path, cfg, err)) {
            std::fprintf(stderr, "zrmatch: %s\n", err.c_str());
            return 1;
        }
    }

    init_logging(role, log_dir);
    demo_opt.config_path = config_path;
    demo_opt.log_dir     = log_dir;

    if (role == "matcher") {
        rc = zrm::run_matcher(cfg, mopt);
    } else if (role == "sequencer") {
        rc = zrm::run_sequencer(cfg, sopt);
    } else if (role == "distributor") {
        rc = zrm::run_distributor(cfg, dopt);
    } else if (role == "demo") {
        rc = zrm::run_demo(cfg, demo_opt);
    } else {
        rc = zrm::run_clean(cfg, mopt.instance);
    }
    ZRLOG_FINI();
    return rc;
}
