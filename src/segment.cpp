// 共享内存段的创建与附着。冷路径：只在进程启动 / 退出时调用。

#include "zrm/segment.hpp"

#include <chrono>
#include <cstdint>
#include <new>
#include <string>
#include <thread>

#include "zrm/config.hpp"
#include "zrm/shm.hpp"

namespace zrm {
namespace {

// 创建方可能尚未写完段头（POSIX 上名字一创建就可见），附着方等一小会儿。
constexpr int kInitRetries    = 200;
constexpr int kInitRetryMs    = 10;

bool header_ready(const SegmentHeader& h) noexcept {
    return h.magic.load(std::memory_order_acquire) != 0;
}

}  // namespace

bool Segment::create(const std::string& instance, const ShardConfig& cfg, std::string& err) {
    if (!shm::valid_instance(instance)) {
        err = "invalid instance name (allowed: [A-Za-z0-9_-], 1-48 chars)";
        return false;
    }
    if (!shm::create(shm::segment_name(instance, cfg.shard_id), kSegmentBytes, map_, err)) {
        return false;
    }

    // 只有创建方构造：环的构造函数会清零全部槽位并预触页。
    SegmentHeader* hdr = new (at(kHeaderOff)) SegmentHeader{};
    SegmentControl* ctl = new (at(kControlOff)) SegmentControl{};
    MatchIn* in  = new (at(kMatchInOff)) MatchIn();
    MatchOut* out = new (at(kMatchOutOff)) MatchOut();
    (void)ctl;
    (void)in;
    (void)out;

    hdr->layout        = kSegmentLayout;
    hdr->shard_id      = cfg.shard_id;
    hdr->config_hash   = config_hash(cfg);
    hdr->generation    = 0;
    hdr->segment_bytes = kSegmentBytes;
    hdr->match_in_off  = kMatchInOff;
    hdr->match_out_off = kMatchOutOff;
    hdr->control_off   = kControlOff;
    // magic 最后写入：附着方读到它即说明上面全部字段已可见。
    hdr->magic.store(kSegmentMagic, std::memory_order_release);
    return true;
}

bool Segment::attach(const std::string& instance, const ShardConfig& cfg, std::string& err) {
    if (!shm::valid_instance(instance)) {
        err = "invalid instance name (allowed: [A-Za-z0-9_-], 1-48 chars)";
        return false;
    }
    if (!shm::open(shm::segment_name(instance, cfg.shard_id), kSegmentBytes, map_, err)) {
        return false;
    }

    const SegmentHeader* hdr = reinterpret_cast<const SegmentHeader*>(at(kHeaderOff));
    for (int i = 0; i < kInitRetries && !header_ready(*hdr); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(kInitRetryMs));
    }

    auto fail = [this, &err](const char* what) {
        err = what;
        close();
        return false;
    };
    if (hdr->magic.load(std::memory_order_acquire) != kSegmentMagic) {
        return fail("bad segment magic (not a zrmatch segment, or still initializing)");
    }
    if (hdr->layout != kSegmentLayout) {
        return fail("segment layout mismatch (different build?)");
    }
    if (hdr->shard_id != cfg.shard_id) {
        return fail("segment belongs to a different shard");
    }
    if (hdr->config_hash != config_hash(cfg)) {
        return fail("config hash mismatch: the two sides are using different configs");
    }
    if (hdr->segment_bytes != kSegmentBytes || hdr->match_in_off != kMatchInOff ||
        hdr->match_out_off != kMatchOutOff || hdr->control_off != kControlOff) {
        return fail("segment geometry mismatch (different compiler options?)");
    }
    return true;
}

void Segment::close() noexcept {
    shm::close(map_);
}

void Segment::destroy() noexcept {
    if (!map_.name.empty()) {
        shm::destroy(map_.name);
    }
}

}  // namespace zrm
