#pragma once

// 三个角色的入口：matcher（撮合服务）、sequencer（定序）、distributor（分发服务）。
// 三者是独立进程，通过共享内存里的 match_in / match_out 两个 SPSC 环通信。
// 返回值即进程退出码：0 成功；1 参数或配置错误；2 共享段错误；3 对端未就绪；4 超时。

#include <cstdint>
#include <string>

#include "zrm/config.hpp"

namespace zrm {

struct MatcherOptions {
    std::string   instance          = "default";
    std::uint32_t stats_interval_ms = 1000;  // 统计输出间隔；0 关闭
    std::uint32_t batch             = 64;    // 每次从 match_in 取的命令数上限
    bool          yield_spin        = false; // true：空转时让出时间片（超卖 / VM）
    int           cpu               = -1;    // 绑定的逻辑核；-1 由 OS 调度
    bool          realtime          = false; // 设高优先级（需权限）
};

struct SequencerOptions {
    std::string   instance      = "default";
    std::uint64_t count         = 1000000;  // 发送的命令数
    std::uint64_t seed          = 1;
    std::uint32_t batch         = 64;
    std::uint32_t ready_wait_ms = 5000;     // 等撮合进程就绪的超时
    bool          keep_running  = false;    // true：发完后不请求撮合进程停机
    bool          yield_spin    = false;
    int           cpu           = -1;
};

struct DistributorOptions {
    std::string   instance   = "default";
    std::string   dump_file;                // 非空：把事件逐条写入该文件
    std::uint32_t batch      = 64;
    std::uint32_t timeout_ms = 30000;       // 整体超时（防撮合进程中途消失）
    bool          yield_spin = false;
    int           cpu        = -1;
};

struct DemoOptions {
    std::string   config_path;            // 传给子进程的 --config
    std::string   instance      = "default";
    std::string   log_dir;                // 非空：转交给子进程的 --log-dir
    std::string   dump_file;              // 非空：转交给 distributor 子进程
    std::uint64_t count         = 1000000;
    std::uint64_t seed          = 1;
    int           matcher_cpu   = -1;     // 转交给 matcher 子进程
    int           distributor_cpu = -1;     // 转交给 distributor 子进程
    int           sequencer_cpu   = -1;     // 本进程（sequencer）；不可与 matcher_cpu 相同
    bool          realtime      = false;
};

// master：多分片 supervisor（nginx main/worker 模型）。
// 每个分片是一个独立的 matcher 进程（共享段 zrm_<instance>_shard<id>），
// master 只负责拉起、等待、崩溃重启、优雅停机，不碰共享段数据面。
struct MasterOptions {
    std::string   config_path;             // 传给子进程的 --config
    std::string   instance;                // 集群 instance（默认取集群配置里的）
    std::string   log_dir;                 // 非空：转交给子进程的 --log-dir
    std::uint32_t stop_timeout_ms = 30000; // 停机时等子进程排空的超时
    std::uint32_t run_ms          = 0;     // >0：运行 N 毫秒后自动优雅停机（测试/脚本用）
    bool          yield_spin      = false;
    bool          realtime        = false;
};

int run_matcher(const ShardConfig& cfg, const MatcherOptions& opt);
int run_sequencer(const ShardConfig& cfg, const SequencerOptions& opt);
int run_distributor(const ShardConfig& cfg, const DistributorOptions& opt);
int run_clean(const ShardConfig& cfg, const std::string& instance);

// 一键演示：拉起 matcher 与 distributor 两个子进程，本进程扮演 sequencer 发完命令。
int run_demo(const ShardConfig& cfg, const DemoOptions& opt);

// 多分片 supervisor：按集群配置为每个分片拉起一个 matcher 进程并看护。
int run_master(const ClusterConfig& cluster, const MasterOptions& opt);

}  // namespace zrm
