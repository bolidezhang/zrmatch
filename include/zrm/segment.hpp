#pragma once

// 共享内存段：段头 + 控制块 + match_in + match_out。
// 撮合进程创建并构造两个环；网关进程与发布进程按名字打开、映射、校验段头后直接使用。
//
// 设计约束：
//   - 段内不放指针。环的全部状态是读写索引 + 内联定长数组，按偏移量定位，
//     两个进程映射到不同虚拟地址也安全。
//   - 只有创建方构造对象（placement new）。附着方只 reinterpret_cast，
//     绝不重新构造，否则会清零在途数据。
//   - 两侧必须同一工具链与编译选项（ABI 一致）；偏移量由编译期 sizeof 决定，
//     不一致时附着会失败。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "zrm/config.hpp"
#include "zrm/rings.hpp"
#include "zrm/shm.hpp"
#include "zrm/types.hpp"

namespace zrm {

inline constexpr std::uint64_t kSegmentMagic  = 0x5A524D5F53454731ull;  // "ZRM_SEG1"
inline constexpr std::uint32_t kSegmentLayout = 1;

struct alignas(kCacheLine) SegmentHeader {
    // 最后写入（release）：附着方读到正确 magic 即说明其余字段已可见。
    std::atomic<std::uint64_t> magic{0};
    std::uint32_t layout        = 0;
    std::uint32_t shard_id      = 0;
    std::uint64_t config_hash   = 0;  // 双方配置不一致时拒绝附着
    std::uint64_t generation    = 0;  // 预留：重建段时递增
    std::uint64_t segment_bytes = 0;
    std::uint64_t match_in_off  = 0;
    std::uint64_t match_out_off = 0;
    std::uint64_t control_off   = 0;
};
static_assert(sizeof(SegmentHeader) == kCacheLine, "SegmentHeader must be one cache line");

// 撮合进程的生命周期状态（跨进程可见）。
enum : std::uint32_t {
    kStateInit    = 0,  // 段已创建，撮合进程尚未就绪
    kStateRunning = 1,  // 撮合进程在跑
    kStateStopped = 2,  // 撮合进程已退出，match_out 中不再有新事件
};

// 跨进程的控制与统计。全部是 lock-free 原子量。
// 64B 对齐使整个结构独占一条缓存行（MSVC 会提示 C4324 填充，属预期）。
#pragma warning(push)
#pragma warning(disable : 4324)
struct alignas(kCacheLine) SegmentControl {
    std::atomic<std::uint32_t> state{0};      // kState*
    std::atomic<std::uint32_t> stop{0};       // 非 0：请求撮合进程停机
    std::atomic<std::uint32_t> exit_code{0};  // 撮合进程退出码
    std::atomic<std::uint32_t> reserved{0};
    std::atomic<std::uint64_t> commands{0};   // 已处理命令数
    std::atomic<std::uint64_t> events{0};     // 已产出事件数（含停机时被丢弃的）
    std::atomic<std::uint64_t> fills{0};      // 成交笔数
    std::atomic<std::uint64_t> rejected{0};   // 拒单数（含撤单失败）
    std::atomic<std::uint64_t> stalls{0};     // match_out 满导致的自旋次数
    std::atomic<std::uint64_t> dropped{0};    // 停机期间被迫丢弃的事件数
    std::atomic<std::uint64_t> heartbeat{0};  // 撮合进程低频递增
};
static_assert(std::atomic<std::uint64_t>::is_always_lock_free, "cross-process atomics must be lock-free");
static_assert(std::atomic<std::uint32_t>::is_always_lock_free, "cross-process atomics must be lock-free");
#pragma warning(pop)

// 向上取整到 a 的倍数。命名空间级 constexpr 函数：MSVC 不允许在类内用
// 静态成员函数初始化另一个静态 constexpr 成员。
constexpr std::size_t align_up(std::size_t v, std::size_t a) noexcept {
    return (v + a - 1) / a * a;
}

class Segment {
public:
    // 偏移量与总长：编译期由 sizeof 决定，两侧不一致时附着失败。
    //
    // 每个环的偏移量都向上取整到它自己的 alignof：ExecutionReport 带 16B 的
    // trade_id，若未来改为 128B 对齐，MatchOut 也不会与 MatchIn 错位。
    static constexpr std::size_t kHeaderOff   = 0;
    static constexpr std::size_t kControlOff  = sizeof(SegmentHeader);
    static constexpr std::size_t kMatchInOff  = align_up(kControlOff + sizeof(SegmentControl),
                                                         alignof(MatchIn));
    static constexpr std::size_t kMatchOutOff = align_up(kMatchInOff + sizeof(MatchIn),
                                                         alignof(MatchOut));
    static constexpr std::size_t kSegmentBytes = align_up(kMatchOutOff + sizeof(MatchOut), 4096);

    // 映射基址至少按页对齐（4096），所以只要偏移量是 alignof 的倍数，环就满足对齐。
    static_assert(kHeaderOff % alignof(SegmentHeader) == 0);
    static_assert(kControlOff % alignof(SegmentControl) == 0);
    static_assert(kMatchInOff % alignof(MatchIn) == 0, "match_in offset misaligned");
    static_assert(kMatchOutOff % alignof(MatchOut) == 0, "match_out offset misaligned");
    static_assert(kSegmentBytes % 4096 == 0, "segment size must be page aligned");

    Segment() = default;
    ~Segment() {
        close();
    }
    Segment(const Segment&) = delete;
    Segment& operator=(const Segment&) = delete;

    // 创建并构造两个环。段已存在时失败（先运行 `zrmatch clean` 清理）。
    bool create(const std::string& instance, const ShardConfig& cfg, std::string& err);

    // 附着：映射并校验段头，不构造环。
    bool attach(const std::string& instance, const ShardConfig& cfg, std::string& err);

    // 解除映射并关闭句柄。
    void close() noexcept;

    // 删除命名对象。POSIX 立即生效；Windows 上对象在全部句柄关闭后自动消失。
    void destroy() noexcept;

    const std::string& name() const noexcept {
        return map_.name;
    }

    SegmentHeader& header() noexcept {
        return *reinterpret_cast<SegmentHeader*>(at(kHeaderOff));
    }
    SegmentControl& control() noexcept {
        return *reinterpret_cast<SegmentControl*>(at(kControlOff));
    }
    MatchIn& match_in() noexcept {
        return *reinterpret_cast<MatchIn*>(at(kMatchInOff));
    }
    MatchOut& match_out() noexcept {
        return *reinterpret_cast<MatchOut*>(at(kMatchOutOff));
    }

private:
    void* at(std::size_t off) noexcept {
        return static_cast<char*>(map_.base) + off;
    }

    shm::Mapping map_;
};

}  // namespace zrm
