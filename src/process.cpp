// 子进程的启动与等待。冷路径：只在 demo 与端到端测试中调用。

#include "zrm/process.hpp"

#include <chrono>
#include <cstddef>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
    #define WIN32_LEAN_AND_MEAN
    #include <windows.h>
#else
    #include <cerrno>
    #include <cstring>
    #include <signal.h>
    #include <sys/types.h>
    #include <sys/wait.h>
    #include <unistd.h>
#endif

namespace zrm::proc {
namespace {

std::string g_self_path;

}  // namespace

void set_self_path(const char* argv0) noexcept {
#if defined(_WIN32)
    char buf[MAX_PATH];
    const DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        g_self_path.assign(buf, n);
        return;
    }
#else
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        g_self_path.assign(buf, static_cast<std::size_t>(n));
        return;
    }
#endif
    g_self_path = (argv0 != nullptr) ? argv0 : "";
}

const std::string& self_path() noexcept {
    return g_self_path;
}

#if defined(_WIN32)

bool spawn(const std::string& exe, const std::vector<std::string>& args, Child& out,
           std::string& err) {
    // CreateProcessA 需要可写的命令行缓冲区；每个参数加引号（本项目的参数不含引号）。
    std::string cmd = "\"" + exe + "\"";
    for (const std::string& a : args) {
        cmd += " \"";
        cmd += a;
        cmd += "\"";
    }
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessA(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                       &si, &pi) == 0) {
        err = "CreateProcess failed (GetLastError=" +
              std::to_string(static_cast<unsigned long>(GetLastError())) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    out.handle = pi.hProcess;
    return true;
}

int wait(Child& c, std::uint32_t timeout_ms) noexcept {
    if (c.handle == nullptr) {
        return -1;
    }
    if (WaitForSingleObject(static_cast<HANDLE>(c.handle), timeout_ms) != WAIT_OBJECT_0) {
        return -1;
    }
    DWORD code = 0;
    const BOOL ok = GetExitCodeProcess(static_cast<HANDLE>(c.handle), &code);
    CloseHandle(static_cast<HANDLE>(c.handle));
    c.handle = nullptr;
    return ok != 0 ? static_cast<int>(code) : -1;
}

void kill(Child& c) noexcept {
    if (c.handle != nullptr) {
        TerminateProcess(static_cast<HANDLE>(c.handle), 1);
        CloseHandle(static_cast<HANDLE>(c.handle));
        c.handle = nullptr;
    }
}

bool try_wait(Child& c, int& exit_code) noexcept {
    if (c.handle == nullptr) {
        return false;
    }
    if (WaitForSingleObject(static_cast<HANDLE>(c.handle), 0) != WAIT_OBJECT_0) {
        return false;
    }
    DWORD code = 0;
    const BOOL ok = GetExitCodeProcess(static_cast<HANDLE>(c.handle), &code);
    CloseHandle(static_cast<HANDLE>(c.handle));
    c.handle = nullptr;
    exit_code = ok != 0 ? static_cast<int>(code) : -1;
    return true;
}

#else  // POSIX

bool spawn(const std::string& exe, const std::vector<std::string>& args, Child& out,
           std::string& err) {
    std::vector<std::string> argv_s;
    argv_s.reserve(args.size() + 1);
    argv_s.push_back(exe);
    for (const std::string& a : args) {
        argv_s.push_back(a);
    }
    std::vector<char*> argv;
    argv.reserve(argv_s.size() + 1);
    for (std::string& s : argv_s) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    const pid_t pid = fork();
    if (pid < 0) {
        err = std::string("fork failed: ") + std::strerror(errno);
        return false;
    }
    if (pid == 0) {
        execv(exe.c_str(), argv.data());
        _exit(127);
    }
    out.pid = static_cast<int>(pid);
    return true;
}

int wait(Child& c, std::uint32_t timeout_ms) noexcept {
    if (c.pid < 0) {
        return -1;
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        int status = 0;
        const pid_t r = waitpid(static_cast<pid_t>(c.pid), &status, WNOHANG);
        if (r == static_cast<pid_t>(c.pid)) {
            c.pid = -1;
            return WIFEXITED(status) != 0 ? WEXITSTATUS(status) : -1;
        }
        if (r < 0) {
            c.pid = -1;
            return -1;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void kill(Child& c) noexcept {
    if (c.pid >= 0) {
        ::kill(static_cast<pid_t>(c.pid), SIGKILL);
        int status = 0;
        waitpid(static_cast<pid_t>(c.pid), &status, 0);
        c.pid = -1;
    }
}

bool try_wait(Child& c, int& exit_code) noexcept {
    if (c.pid < 0) {
        return false;
    }
    int status = 0;
    const pid_t r = waitpid(static_cast<pid_t>(c.pid), &status, WNOHANG);
    if (r == static_cast<pid_t>(c.pid)) {
        c.pid = -1;
        exit_code = WIFEXITED(status) != 0 ? WEXITSTATUS(status) : -1;
        return true;
    }
    return false;
}

#endif

bool spawn_self(const std::vector<std::string>& args, Child& out, std::string& err) {
    if (g_self_path.empty()) {
        err = "self path unknown";
        return false;
    }
    return spawn(g_self_path, args, out, err);
}

}  // namespace zrm::proc
