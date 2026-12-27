// The HFS+ metadata journal: replay after a crash, and write-ahead logging.
#pragma once
#include <functional>
#include "device.h"

namespace hfs {
class Journal {
public:
    struct Block { u64 off; const u8* data; u32 len; };

    Journal(Device& dev, u64 off, u64 size);
    bool empty() const { return start_ == end_; }
    // Passes every logged block to sink, oldest first. Throws if the journal cannot be trusted.
    void replay(const std::function<void(u64 off, const u8* data, u32 len)>& sink);
    // Logs the blocks as one transaction. When this returns the transaction is durable.
    void append(const std::vector<Block>& blocks);
    // The size of the block that covers a disk offset in the newest old transaction that has one,
    // or 0. This shows which block size macOS uses for it.
    u32 lastBlockSize(u64 off);
    // The unit that logged blocks must be aligned to.
    u32 unit() const { return hdrSize_; }
    // Marks everything logged so far as applied.
    void checkpoint();
    // Largest total of block bytes that is accepted by append().
    u64 capacity() const;

private:
    u32 g32(const u8* p) const { return big_ ? be32(p) : le32(p); }
    u64 g64(const u8* p) const { return big_ ? be64(p) : le64(p); }
    u16 g16(const u8* p) const { return big_ ? be16(p) : le16(p); }
    void p16(u8* p, u16 v) const;
    void p32(u8* p, u32 v) const;
    void p64(u8* p, u64 v) const;
    void ringRead(u64 pos, u8* buf, size_t len);
    void ringWrite(u64 pos, const u8* buf, size_t len);
    u64 advance(u64 pos, u64 n) const;
    void writeHeader();

    Device& dev_;
    u64 off_, size_ = 0, start_ = 0, end_ = 0;
    u32 hdrSize_ = 0, listSize_ = 0, seq_ = 0;
    bool big_ = false;
    Bytes header_;
};
}  // namespace hfs
