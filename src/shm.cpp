// 命名共享内存的跨平台实现。冷路径：只在进程启动 / 退出时调用。

#include "zrm/shm.hpp"

#include <string>

#if defined(_WIN32)
    #define WIN32_LEAN_AND_MEAN
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#else
    #include <cerrno>
    #include <cstring>
    #include <fcntl.h>
    #include <sys/mman.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace zrm::shm {

std::string segment_name(const std::string& instance, std::uint32_t shard_id) {
    const std::string base = "zrm_" + instance + "_shard" + std::to_string(shard_id);
#if defined(_WIN32)
    // Local\：同一登录会话内的进程互相可见，无需 SeCreateGlobalPrivilege。
    // 跨会话（服务 + 桌面进程）需改成 Global\ 并授予该特权。
    return "Local\\" + base;
#else
    return "/" + base;
#endif
}

bool valid_instance(const std::string& instance) noexcept {
    if (instance.empty() || instance.size() > 48) {
        return false;
    }
    for (const char c : instance) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

#if defined(_WIN32)

namespace {

std::string win_error(const char* what) {
    const DWORD e = GetLastError();
    return std::string(what) + " (GetLastError=" +
           std::to_string(static_cast<unsigned long>(e)) + ")";
}

}  // namespace

bool create(const std::string& name, std::size_t bytes, Mapping& out, std::string& err) {
    // CreateFileMapping 成功时不复位 LastError；先清零，避免把线程上残留的
    // ERROR_ALREADY_EXISTS 误判成"段已存在"。
    SetLastError(ERROR_SUCCESS);
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                  static_cast<DWORD>(bytes >> 32),
                                  static_cast<DWORD>(bytes & 0xFFFFFFFFu), name.c_str());
    if (h == nullptr) {
        err = win_error("CreateFileMapping failed");
        return false;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        err = "segment already exists: " + name;
        return false;
    }
    void* p = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
    if (p == nullptr) {
        err = win_error("MapViewOfFile failed");
        CloseHandle(h);
        return false;
    }
    out.base   = p;
    out.bytes  = bytes;
    out.name   = name;
    out.handle = h;
    return true;
}

bool open(const std::string& name, std::size_t bytes, Mapping& out, std::string& err) {
    HANDLE h = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
    if (h == nullptr) {
        err = "segment not found: " + name + " " + win_error("(OpenFileMapping)");
        return false;
    }
    void* p = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
    if (p == nullptr) {
        err = win_error("MapViewOfFile failed");
        CloseHandle(h);
        return false;
    }
    out.base   = p;
    out.bytes  = bytes;
    out.name   = name;
    out.handle = h;
    return true;
}

void close(Mapping& m) noexcept {
    if (m.base != nullptr) {
        UnmapViewOfFile(m.base);
    }
    if (m.handle != nullptr) {
        CloseHandle(static_cast<HANDLE>(m.handle));
    }
    m.base   = nullptr;
    m.handle = nullptr;
    m.bytes  = 0;
}

void destroy(const std::string&) noexcept {
    // Windows 的命名内核对象在全部句柄关闭后自动消失。
}

#else  // POSIX

namespace {

std::string posix_error(const char* what) {
    return std::string(what) + ": " + std::strerror(errno);
}

}  // namespace

bool create(const std::string& name, std::size_t bytes, Mapping& out, std::string& err) {
    const int fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
        if (errno == EEXIST) {
            err = "segment already exists: " + name;
            return false;
        }
        err = posix_error("shm_open failed");
        return false;
    }
    if (ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
        err = posix_error("ftruncate failed");
        ::close(fd);
        shm_unlink(name.c_str());
        return false;
    }
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        err = posix_error("mmap failed");
        ::close(fd);
        shm_unlink(name.c_str());
        return false;
    }
    out.base  = p;
    out.bytes = bytes;
    out.name  = name;
    out.fd    = fd;
    return true;
}

bool open(const std::string& name, std::size_t bytes, Mapping& out, std::string& err) {
    const int fd = shm_open(name.c_str(), O_RDWR, 0);
    if (fd < 0) {
        if (errno == ENOENT) {
            err = "segment not found: " + name;
            return false;
        }
        err = posix_error("shm_open failed");
        return false;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 || static_cast<std::size_t>(st.st_size) < bytes) {
        err = "segment size mismatch: " + name;
        ::close(fd);
        return false;
    }
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        err = posix_error("mmap failed");
        ::close(fd);
        return false;
    }
    out.base  = p;
    out.bytes = bytes;
    out.name  = name;
    out.fd    = fd;
    return true;
}

void close(Mapping& m) noexcept {
    if (m.base != nullptr) {
        munmap(m.base, m.bytes);
    }
    if (m.fd >= 0) {
        ::close(m.fd);
    }
    m.base  = nullptr;
    m.fd    = -1;
    m.bytes = 0;
}

void destroy(const std::string& name) noexcept {
    shm_unlink(name.c_str());
}

#endif

}  // namespace zrm::shm
