#pragma once

// 命名共享内存段：创建 / 打开 / 映射 / 解除映射。
// match_in 与 match_out 所在的段由撮合进程创建，网关（生产端）与发布进程（消费端）
// 按名字打开并映射到各自的地址空间。映射基址至少按页对齐，满足 64B 对齐要求。

#include <cstddef>
#include <cstdint>
#include <string>

namespace zrm::shm {

struct Mapping {
    void*       base  = nullptr;
    std::size_t bytes = 0;
    std::string name;
#if defined(_WIN32)
    void* handle = nullptr;  // HANDLE
#else
    int fd = -1;
#endif
};

// 段名：POSIX 为 "/zrm_<instance>_shard<id>"，Windows 为 "Global\zrm_<instance>_shard<id>"。
std::string segment_name(const std::string& instance, std::uint32_t shard_id);

// instance 只允许 [A-Za-z0-9_-]，长度 1–48（POSIX 的 shm 名不允许含 '/'）。
bool valid_instance(const std::string& instance) noexcept;

// 新建段并映射。段已存在时失败（err 提示先 destroy 清理）。
bool create(const std::string& name, std::size_t bytes, Mapping& out, std::string& err);

// 打开已存在的段并映射；不存在或大小不足时失败。
bool open(const std::string& name, std::size_t bytes, Mapping& out, std::string& err);

// 解除映射并关闭句柄。
void close(Mapping& m) noexcept;

// 删除命名对象。POSIX：shm_unlink；Windows：对象在全部句柄关闭后自动消失，此处无操作。
void destroy(const std::string& name) noexcept;

}  // namespace zrm::shm
