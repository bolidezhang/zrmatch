// 测试入口。带 --child <role> <config> <instance> 参数时作为子进程扮演一个角色，
// 供端到端测试拉起真实的 matcher / distributor / sequencer 进程。

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "test_framework.hpp"

#include "zrm/config.hpp"
#include "zrm/process.hpp"
#include "zrm/service.hpp"

namespace zrmtest {

std::vector<TestCase>& registry() {
    static std::vector<TestCase> r;
    return r;
}

Registrar::Registrar(const char* name, void (*fn)()) {
    registry().push_back(TestCase{name, fn});
}

int g_checks   = 0;
int g_failures = 0;

void report_failure(const char* file, int line, const std::string& msg) {
    ++g_failures;
    // 只打印前 20 条失败，避免差分测试刷屏。
    if (g_failures <= 20) {
        std::printf("    FAIL %s:%d  %s\n", file, line, msg.c_str());
    }
}

}  // namespace zrmtest

namespace {

int run_child(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "child: usage: --child <role> <config> <instance>\n");
        return 64;
    }
    const std::string role = argv[0];
    const std::string config = argv[1];
    const std::string instance = argv[2];

    zrm::ShardConfig cfg;
    std::string err;
    if (!zrm::load_config(config, cfg, err)) {
        std::fprintf(stderr, "child: %s\n", err.c_str());
        return 1;
    }
    if (role == "matcher") {
        zrm::MatcherOptions opt;
        opt.instance = instance;
        opt.stats_interval_ms = 0;  // 测试中不输出周期性统计
        return zrm::run_matcher(cfg, opt);
    }
    if (role == "distributor") {
        zrm::DistributorOptions opt;
        opt.instance = instance;
        opt.timeout_ms = 30000;
        if (argc >= 4) {
            opt.dump_file = argv[3];
        }
        return zrm::run_distributor(cfg, opt);
    }
    if (role == "sequencer") {
        zrm::SequencerOptions opt;
        opt.instance = instance;
        opt.count = 20000;
        return zrm::run_sequencer(cfg, opt);
    }
    if (role == "master") {
        // --child master <cluster-config> <instance> [run_ms]
        zrm::ClusterConfig cluster;
        if (!zrm::load_cluster_config(config, cluster, err)) {
            std::fprintf(stderr, "child: %s\n", err.c_str());
            return 1;
        }
        zrm::MasterOptions opt;
        opt.config_path = config;
        opt.instance = instance;
        opt.stop_timeout_ms = 5000;
        opt.run_ms = (argc >= 4) ? static_cast<std::uint32_t>(std::strtoul(argv[3], nullptr, 10))
                                 : 0;
        return zrm::run_master(cluster, opt);
    }
    std::fprintf(stderr, "child: unknown role %s\n", role.c_str());
    return 64;
}

}  // namespace

int main(int argc, char** argv) {
    zrm::proc::set_self_path(argc > 0 ? argv[0] : nullptr);
    if (argc >= 2 && std::strcmp(argv[1], "--child") == 0) {
        return run_child(argc - 2, argv + 2);
    }

    int failed_tests = 0;
    for (const zrmtest::TestCase& t : zrmtest::registry()) {
        const int before = zrmtest::g_failures;
        t.fn();
        const bool ok = (zrmtest::g_failures == before);
        std::printf("[%s] %s\n", ok ? " OK " : "FAIL", t.name);
        if (!ok) {
            ++failed_tests;
        }
    }
    std::printf("\n%d tests, %d failed, %d checks, %d check failures\n",
                static_cast<int>(zrmtest::registry().size()), failed_tests,
                zrmtest::g_checks, zrmtest::g_failures);
    return failed_tests == 0 ? 0 : 1;
}
