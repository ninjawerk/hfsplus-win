#include "cache.h"
#include <algorithm>

namespace hfs {
u32 MetaCache::length(u64 no) const {
    u64 off = no * unit_;
    if (off >= dev_.size()) corrupt("metadata lies outside the volume");
    return u32(std::min<u64>(unit_, dev_.size() - off));
}
MetaCache::Buf& MetaCache::load(u64 no) {
    auto it = bufs_.find(no);
    if (it != bufs_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second.lru);
        return it->second;
    }
    Buf b;
    b.data.resize(unit_);
    dev_.read(no * unit_, b.data.data(), length(no));
    lru_.push_front(no);
    b.lru = lru_.begin();
    return bufs_.emplace(no, std::move(b)).first->second;
}
u8* MetaCache::modify(u64 no) {
    Buf& b = load(no);
    if (active_ && !undo_.count(no)) undo_.emplace(no, Undo{b.data, b.dirty});
    if (!b.dirty) { b.dirty = true; dirty_.push_back(no); }
    return b.data.data();
}
void MetaCache::begin() {
    undo_.clear();
    active_ = true;
    if (bufs_.size() <= limit_) return;
    for (auto it = lru_.end(); it != lru_.begin() && bufs_.size() > limit_ * 3 / 4;) {
        --it;
        auto b = bufs_.find(*it);
        if (b->second.dirty) continue;
        bufs_.erase(b);
        it = lru_.erase(it);
    }
}
void MetaCache::rollback() {
    for (auto& [no, u] : undo_) {
        Buf& b = bufs_.at(no);
        b.data = std::move(u.data);
        b.dirty = u.dirty;
    }
    dirty_.erase(std::remove_if(dirty_.begin(), dirty_.end(), [&](u64 n) { return !bufs_.at(n).dirty; }), dirty_.end());
    undo_.clear();
    active_ = false;
}
std::vector<MetaCache::Dirty> MetaCache::dirty() {
    std::sort(dirty_.begin(), dirty_.end());
    std::vector<Dirty> out;
    out.reserve(dirty_.size());
    for (auto n : dirty_) out.push_back({n * unit_, bufs_.at(n).data.data(), length(n)});
    return out;
}
}  // namespace hfs
