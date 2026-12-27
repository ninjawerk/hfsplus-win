// HFS+ B-trees. Keys are passed as raw on-disk bytes including the 2-byte length.
#pragma once
#include <functional>
#include <optional>
#include "common.h"

namespace hfs {
struct Extent {
    u32 start = 0, count = 0;
    bool operator==(const Extent&) const = default;
};
struct Fork {
    u64 logical = 0;
    u32 clump = 0, blocks = 0;
    std::vector<Extent> ext;
};

// What a tree needs from the volume that contains it.
struct ForkStore {
    virtual ~ForkStore() = default;
    virtual void metaRead(const Fork& f, u64 off, u8* dst, size_t len) = 0;
    virtual void metaWrite(const Fork& f, u64 off, const u8* src, size_t len) = 0;
    // Adds at least minBytes of zeroed space and updates f.
    virtual void metaGrow(u32 fileId, Fork& f, u64 minBytes) = 0;
};

class BTree {
public:
    using Cmp = int (*)(const u8* a, const u8* b);
    struct Record { Bytes key, data; };

    class Cursor {
    public:
        bool valid() const { return idx_ >= 0; }
        const u8* key() const;
        std::pair<const u8*, size_t> data() const;
        void next();
    private:
        friend class BTree;
        BTree* t_ = nullptr;
        Bytes buf_;
        u32 node_ = 0;
        int idx_ = -1;
        u32 steps_ = 0;
    };

    BTree(ForkStore& s, u32 fileId) : store_(s), id_(fileId) {}
    void load(const Fork& f);   // reads the header; throws if it makes no sense
    void setCompare(Cmp c) { cmp_ = c; }
    bool present() const { return nodeSize_ != 0; }
    u8 compareType() const { return compareType_; }
    const Fork& fork() const { return fork_; }
    u32 leafRecords() const { return leafRecords_; }

    std::optional<Bytes> find(const Bytes& key);
    Cursor lowerBound(const Bytes& key);     // first record >= key
    bool equal(const Cursor& c, const Bytes& key) const { return cmp_(c.key(), key.data()) == 0; }
    void insert(const Bytes& key, const Bytes& data);
    void erase(const Bytes& key);
    void replace(const Bytes& key, const Bytes& data);
    void flushHeader();
    u32 verify();                            // walks the whole tree; returns the leaf record count

private:
    struct Node { u32 no; Bytes buf; };
    using Rec = Bytes;
    using Path = std::vector<std::pair<u32, int>>;

    Node read(u32 no, int height);
    void write(u32 no, const Bytes& buf);
    void check(u32 no, const Bytes& b, int height) const;
    static int count(const Bytes& b) { return be16(b.data() + 10); }
    u16 offset(const Bytes& b, int i) const { return be16(b.data() + nodeSize_ - 2 * size_t(i + 1)); }
    std::pair<const u8*, size_t> rec(const Bytes& b, int i) const;
    size_t keyArea(const u8* key, bool index) const;
    int upper(const Bytes& b, const u8* key) const;   // last record <= key, or -1
    Node descend(const u8* key, int height);
    std::vector<Rec> records(const Bytes& b) const;
    bool fits(const std::vector<Rec>& r) const;
    void rebuild(Bytes& b, const std::vector<Rec>& r, size_t from, size_t to) const;
    Bytes indexRecord(const Bytes& rec, u32 child) const;
    void store(Node& n, std::vector<Rec>& r, const Bytes& oldFirst);
    void insertAt(int height, Rec r);
    void updateIndex(int height, const Bytes& oldKey, u32 child, const Bytes& newRec);
    void removeIndex(int height, const Bytes& oldKey, u32 child);
    void collapse();
    u32 allocNode();
    void freeNode(u32 no);
    void grow();
    void loadMaps();

    ForkStore& store_;
    u32 id_;
    Fork fork_;
    Cmp cmp_ = nullptr;
    u16 depth_ = 0, nodeSize_ = 0, maxKey_ = 0;
    u32 root_ = 0, leafRecords_ = 0, firstLeaf_ = 0, lastLeaf_ = 0, total_ = 0, free_ = 0, clump_ = 0, attrs_ = 0;
    u8 compareType_ = 0;
    bool headerDirty_ = false;
    struct Map { u32 node; u32 off, len; };
    std::vector<Map> maps_;
    u32 hint_ = 0;
};
}  // namespace hfs
