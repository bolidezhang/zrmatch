#pragma once

// 启动并等待子进程。只用于 demo 与端到端测试（冷路径）。

#include <cstdint>
#include <string>
#include <vector>

namespace zrm::proc {

struct Child {
#if defined(_WIN32)
    void* handle = nullptr;  // HANDLE
#else
    int pid = -1;
#endif
};

// 记录本进程的可执行文件路径（main 入口处调用一次）。
void set_self_path(const char* argv0) noexcept;

// 取本进程的可执行文件路径（可能为空）。
const std::string& self_path() noexcept;

// 启动 exe。args 不含 argv[0]。
bool spawn(const std::string& exe, const std::vector<std::string>& args, Child& out,
           std::string& err);

// 以给定参数启动本可执行文件的另一个实例。
bool spawn_self(const std::vector<std::string>& args, Child& out, std::string& err);

// 等待子进程退出，返回其退出码；超时返回 -1（子进程可能仍在运行）。
int wait(Child& c, std::uint32_t timeout_ms) noexcept;

// 非阻塞查询：已退出返回 true 并写 exit_code（同时释放 handle / pid），
// 仍在运行返回 false。master 轮询看护用。
bool try_wait(Child& c, int& exit_code) noexcept;

// 强制结束子进程。
void kill(Child& c) noexcept;

}  // namespace zrm::proc
