#include "journal.h"
#include <algorithm>

namespace hfs {
namespace {
constexpr u32 kMagic = 0x4a4e4c78, kEndian = 0x12345678;
constexpr u32 kCheckSums = 1, kFirst = 2;
constexpr size_t kHeaderSum = 44, kListSum = 32;

u32 checksum(const u8* p, size_t n) {
    u32 c = 0;
    for (size_t i = 0; i < n; i++) c = (c << 8) ^ (c + p[i]);
    return ~c;
}
}  // namespace

void Journal::p16(u8* p, u16 v) const { if (big_) put16(p, v); else { p[0] = u8(v); p[1] = u8(v >> 8); } }
void Journal::p32(u8* p, u32 v) const { if (big_) put32(p, v); else { p16(p, u16(v)); p16(p + 2, u16(v >> 16)); } }
void Journal::p64(u8* p, u64 v) const { if (big_) put64(p, v); else { p32(p, u32(v)); p32(p + 4, u32(v >> 32)); } }

Journal::Journal(Device& dev, u64 off, u64 size) : dev_(dev), off_(off) {
    if (size < 256 * 1024 || size > 1024u * 1024 * 1024 || off > dev.size() || size > dev.size() - off)
        corrupt("journal location is out of range");
    u8 h[512];
    dev.read(off, h, 512);
    if (le32(h) == kMagic && le32(h + 4) == kEndian) big_ = false;
    else if (be32(h) == kMagic && be32(h + 4) == kEndian) big_ = true;
    else corrupt("journal header is not recognised");
    start_ = g64(h + 8);
    end_ = g64(h + 16);
    size_ = g64(h + 24);
    listSize_ = g32(h + 32);
    u32 sum = g32(h + 36);
    hdrSize_ = g32(h + 40);
    seq_ = g32(h + 44);
    std::memset(h + 36, 0, 4);
    if (checksum(h, kHeaderSum) != sum) corrupt("journal header checksum is wrong");
    if (size_ != size) corrupt("journal size does not match the volume");
    if (hdrSize_ < 512 || hdrSize_ > 65536 || (hdrSize_ & (hdrSize_ - 1))) corrupt("journal header size is invalid");
    if (listSize_ < 512 || listSize_ % 512 || listSize_ > size_ / 2) corrupt("journal block list size is invalid");
    if (start_ == size_) start_ = hdrSize_;
    if (end_ == size_) end_ = hdrSize_;
    if (start_ < hdrSize_ || end_ < hdrSize_ || start_ > size_ || end_ > size_ || start_ % 512 || end_ % 512)
        corrupt("journal pointers are invalid");
    header_.resize(hdrSize_);
    dev.read(off, header_.data(), hdrSize_);
}

u64 Journal::advance(u64 pos, u64 n) const {
    pos += n;
    return pos >= size_ ? pos - size_ + hdrSize_ : pos;
}
void Journal::ringRead(u64 pos, u8* buf, size_t len) {
    while (len) {
        size_t n = size_t(std::min<u64>(len, size_ - pos));
        dev_.read(off_ + pos, buf, n);
        buf += n; len -= n;
        pos = advance(pos, n);
    }
}
void Journal::ringWrite(u64 pos, const u8* buf, size_t len) {
    while (len) {
        size_t n = size_t(std::min<u64>(len, size_ - pos));
        dev_.write(off_ + pos, buf, n);
        buf += n; len -= n;
        pos = advance(pos, n);
    }
}
void Journal::writeHeader() {
    u8* h = header_.data();
    p64(h + 8, start_);
    p64(h + 16, end_);
    p32(h + 44, seq_);
    p32(h + 36, 0);
    p32(h + 36, checksum(h, kHeaderSum));
    dev_.write(off_, h, hdrSize_);
}

void Journal::replay(const std::function<void(u64, const u8*, u32)>& sink) {
    if (empty()) return;
    struct Entry { u64 off, pos; u32 len; };
    std::vector<Entry> entries;
    Bytes list(listSize_), data;
    const u64 usable = size_ - hdrSize_;
    u64 pos = start_, seen = 0, goodEnd = start_;
    size_t goodCount = 0;   // entries that belong to complete transactions
    u32 last = 0;
    bool past = false;      // macOS also applies complete transactions that follow the recorded end
    std::string problem;
    while (true) {
        if (pos == end_) past = true;
        if (seen + listSize_ > usable) break;
        ringRead(pos, list.data(), listSize_);
        u32 sum = g32(list.data() + 8);
        p32(list.data() + 8, 0);
        if (checksum(list.data(), kListSum) != sum) { if (!past) problem = "block list checksum is wrong"; break; }
        u32 maxBlocks = g16(list.data()), num = g16(list.data() + 2), used = g32(list.data() + 4);
        u32 flags = g32(list.data() + 12), seq = g32(list.data() + 28);
        if (last && seq && seq != last && seq != last + 1) { if (!past) problem = "transactions are out of order"; break; }
        if (past && !seq) break;
        if (!num || num > maxBlocks || (u64(num) + 1) * 16 > listSize_) { if (!past) problem = "block list is malformed"; break; }
        // A new first header closes the previous transaction.
        if (flags & kFirst) { goodCount = entries.size(); goodEnd = pos; }
        u64 at = advance(pos, listSize_), total = listSize_;
        std::string bad;
        for (u32 i = 1; i < num && bad.empty(); i++) {
            const u8* e = list.data() + 16 + 16 * i;
            u64 bnum = g64(e);
            u32 len = g32(e + 8), want = g32(e + 12);
            if (!len || len % 512 || len > usable || total + len > usable) { bad = "block size is invalid"; break; }
            if (bnum != ~u64(0)) {
                if (bnum > dev_.size() / hdrSize_ || len > dev_.size() - bnum * hdrSize_) { bad = "block is outside the volume"; break; }
                if (flags & kCheckSums) {
                    data.resize(len);
                    ringRead(at, data.data(), len);
                    if (want && checksum(data.data(), len) != want) { bad = "block checksum is wrong"; break; }
                }
                entries.push_back({bnum * hdrSize_, at, len});
            }
            at = advance(at, len);
            total += len;
        }
        if (bad.empty() && total != used) bad = "transaction length is inconsistent";
        if (!bad.empty()) { if (!past) problem = bad; break; }
        last = seq;
        seen += total;
        pos = at;
        if (pos == end_ || past) { goodCount = entries.size(); goodEnd = pos; }
    }
    // Damage before the recorded end means acknowledged changes are missing. Leave it to fsck_hfs.
    if (!problem.empty()) corrupt("journal cannot be replayed: " + problem);
    entries.resize(goodCount);
    for (auto& e : entries) {
        data.resize(e.len);
        ringRead(e.pos, data.data(), e.len);
        sink(e.off, data.data(), e.len);
    }
    end_ = goodEnd;
    if (last > seq_ || seq_ - last > 0x80000000u) seq_ = last;
}

u32 Journal::lastBlockSize(u64 off) {
    // Finished transactions lie just before start_. Look backwards from there, but not for ever.
    const u64 usable = size_ - hdrSize_, window = std::min<u64>(1 << 20, usable - listSize_);
    Bytes buf(size_t(window + listSize_));
    for (u64 back = window; back <= std::min<u64>(usable - listSize_, 32u << 20); back += window) {
        u64 pos = start_ - hdrSize_ >= back ? start_ - back : start_ + usable - back;
        ringRead(pos, buf.data(), buf.size());
        for (u64 at = window; at; ) {
            at -= 512;
            u8 h[kListSum];
            std::memcpy(h, buf.data() + at, sizeof h);
            u32 maxBlocks = g16(h), num = g16(h + 2), sum = g32(h + 8);
            if (num < 2 || num > maxBlocks || (u64(num) + 1) * 16 > listSize_) continue;
            p32(h + 8, 0);
            if (checksum(h, kListSum) != sum) continue;
            for (u32 i = 1; i < num; i++) {
                const u8* e = buf.data() + at + 16 + 16 * i;
                u64 bnum = g64(e);
                u32 len = g32(e + 8);
                if (bnum <= off / hdrSize_ && len >= 512 && len <= 65536 && off - bnum * hdrSize_ < len) return len;
            }
        }
    }
    return 0;
}

u64 Journal::capacity() const {
    u64 usable = size_ - hdrSize_;
    u64 perList = std::min<u64>({listSize_ / 16 - 2, size_ / hdrSize_ - 1, 65534});
    u64 budget = usable * 3 / 4, unit = 4096;
    u64 blocks = budget / unit;
    u64 lists = blocks / perList + 1;
    u64 overhead = lists * listSize_;
    return overhead + unit * 8 >= budget ? 0 : budget - overhead;
}

void Journal::append(const std::vector<Block>& blocks) {
    if (blocks.empty()) return;
    const u32 maxBlocks = u32(std::min<u64>({listSize_ / 16 - 1, size_ / hdrSize_, 65535}));
    if (++seq_ == 0) seq_ = 1;
    u64 total = 0;
    for (auto& b : blocks) total += b.len;
    total += (blocks.size() + maxBlocks - 2) / (maxBlocks - 1) * u64(listSize_);
    if (total >= size_ - hdrSize_) fail(Err::NoSpace, "change is too large for this volume's journal");

    Bytes buf;
    buf.reserve(size_t(total));
    for (size_t i = 0; i < blocks.size();) {
        size_t at = buf.size(), n = std::min<size_t>(blocks.size() - i, maxBlocks - 1);
        buf.resize(at + listSize_);
        u32 used = listSize_;
        for (size_t k = 0; k < n; k++) {
            const Block& b = blocks[i + k];
            if (b.off % hdrSize_ || b.len % hdrSize_) fail(Err::Invalid, "unaligned journal block");
            u8* e = buf.data() + at + 32 + 16 * k;
            p64(e, b.off / hdrSize_);
            p32(e + 8, b.len);
            p32(e + 12, checksum(b.data, b.len));
            buf.insert(buf.end(), b.data, b.data + b.len);
            used += b.len;
        }
        u8* h = buf.data() + at;
        p16(h, u16(maxBlocks));
        p16(h + 2, u16(n + 1));
        p32(h + 4, used);
        p32(h + 12, kCheckSums | (i == 0 ? kFirst : 0));
        p32(h + 28, seq_);
        p32(h + 8, checksum(h, kListSum));
        i += n;
    }
    // The first block list goes last. Until it lands, replay on macOS cannot mistake a
    // partly written transaction for a complete one.
    ringWrite(advance(end_, listSize_), buf.data() + listSize_, buf.size() - listSize_);
    dev_.flush();
    ringWrite(end_, buf.data(), listSize_);
    dev_.flush();
    end_ = advance(end_, buf.size());
    writeHeader();
    dev_.flush();
}

void Journal::checkpoint() {
    start_ = end_;
    writeHeader();
}
}  // namespace hfs
