// Write-back cache for metadata, with per-operation rollback.
// Pointers stay valid until the next begin(); nothing is evicted in between.
#pragma once
#include <list>
#include <unordered_map>
#include "device.h"

namespace hfs {
class MetaCache {
public:
    struct Dirty { u64 off; u8* data; u32 len; };
    MetaCache(Device& d, u32 unit, size_t limit = 96u << 20) : dev_(d), unit_(unit), limit_(limit / unit) {}
    u32 unit() const { return unit_; }
    const u8* get(u64 no) { return load(no).data.data(); }
    u8* modify(u64 no);
    u32 length(u64 no) const;
    void begin();
    void end() { undo_.clear(); active_ = false; }
    void rollback();
    size_t dirtyBytes() const { return dirty_.size() * unit_; }
    std::vector<Dirty> dirty();
    void markClean() { for (auto n : dirty_) bufs_.at(n).dirty = false; dirty_.clear(); }
private:
    struct Buf { Bytes data; bool dirty = false; std::list<u64>::iterator lru; };
    struct Undo { Bytes data; bool dirty; };
    Buf& load(u64 no);
    Device& dev_;
    u32 unit_;
    size_t limit_;
    bool active_ = false;
    std::unordered_map<u64, Buf> bufs_;
    std::unordered_map<u64, Undo> undo_;
    std::list<u64> lru_;
    std::vector<u64> dirty_;
};
}  // namespace hfs
