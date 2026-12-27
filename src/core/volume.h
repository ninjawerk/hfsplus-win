// An HFS+ volume. All public methods are safe to call from several threads.
#pragma once
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include "btree.h"
#include "cache.h"
#include "journal.h"
#include "unicode.h"

namespace hfs {
constexpr u32 kRootId = 2;
constexpr i64 kMacEpoch = 2082844800;  // seconds from 1904 to 1970

enum class Kind { Folder, File, Symlink };

struct Info {
    u32 id = 0;
    Kind kind = Kind::File;
    u64 size = 0, allocated = 0;
    u32 created = 0, modified = 0, changed = 0, accessed = 0;  // seconds since 1904, UTC
    bool readOnly = false, hidden = false;
    bool compressed = false;   // stored with Apple's transparent compression; contents not readable here
    bool hardLink = false;     // cannot be renamed or deleted here
};
struct Entry {
    u32 parent = 0;
    std::u16string name;       // as stored on disk
    std::u16string shown;      // as Windows sees it; unique within its folder, ignoring case
    Info info;
};

class Volume;
// An open file or folder. Shared by everyone who has the same item open.
class Node {
    friend class Volume;
    u32 id = 0, parent = 0;
    std::u16string name;
    Kind kind = Kind::File;
    bool hardLink = false, compressed = false;
    Fork data;                 // files: every extent of the data fork
    u64 size = 0;              // size that callers see
    u64 valid = 0;             // bytes written so far; the rest reads as zero
    u32 modified = 0;
    bool dirty = false, deleted = false;
    int refs = 0;
};
using NodePtr = std::shared_ptr<Node>;

struct Stats { u64 total = 0, free = 0; u32 files = 0, folders = 0, blockSize = 0; };

class Volume : private ForkStore {
public:
    struct Options { bool readOnly = false; };
    Volume(DevicePtr dev, Options opt);
    ~Volume() override;
    Volume(const Volume&) = delete;

    void unmount();            // commits everything and marks the volume clean
    void sync();               // makes everything written so far durable
    bool readOnly() const { return readOnly_; }
    const std::string& readOnlyReason() const { return roReason_; }
    bool caseSensitive() const { return caseSensitive_; }
    bool journaled() const { return journal_ != nullptr; }
    bool replayed() const { return replayed_; }
    std::u16string label();
    u32 createDate() const { return be32(vh_ + 16); }
    Stats stats();

    // Names given to these are Windows-style; see toWindows() and toDisk().
    std::optional<Entry> lookup(u32 parent, std::u16string_view winName);
    std::vector<Entry> list(u32 folder);
    std::string readLink(u32 id);

    NodePtr open(u32 id);
    void close(const NodePtr& n);
    Info info(const NodePtr& n);
    Entry entryOf(const NodePtr& n);
    u32 parentOf(u32 id);
    size_t read(const NodePtr& n, u64 off, void* buf, size_t len);
    enum class Write { Normal, Append, WithinSize };
    size_t write(const NodePtr& n, u64 off, const void* buf, size_t len, Write mode = Write::Normal);
    void resize(const NodePtr& n, u64 size);
    struct Change { std::optional<u32> created, modified, accessed; std::optional<bool> readOnly, hidden; };
    void setInfo(const NodePtr& n, const Change& c);

    u32 create(u32 parent, std::u16string_view winName, bool folder);
    void checkDelete(const NodePtr& n);
    void remove(const NodePtr& n);
    void rename(const NodePtr& n, u32 newParent, std::u16string_view newWinName, bool replace);

    void verifyTrees();

private:
    using Lock = std::unique_lock<std::shared_mutex>;
    struct Key { u32 parent; std::u16string name; };
    struct Found { Key key; Bytes rec; };

    // ForkStore
    void metaRead(const Fork& f, u64 off, u8* dst, size_t len) override;
    void metaWrite(const Fork& f, u64 off, const u8* src, size_t len) override;
    void metaGrow(u32 id, Fork& f, u64 minBytes) override;

    template <class F> void op(F&& body);
    void loadState();
    void flushState();
    void beginWriting();
    void commit();
    void writeHeaders(bool clean);
    void requireWritable() const;

    Fork parseFork(const u8* p) const;
    void putFork(u8* p, const Fork& f, u64 logical) const;
    void loadOverflow(u32 id, u8 type, Fork& f);
    void saveOverflow(u32 id, u8 type, const std::vector<Extent>& was, const std::vector<Extent>& now);

    void setBits(u32 start, u32 count, bool used);
    bool nextFree(u32 from, u32 limit, u32 want, Extent& out);
    Extent allocate(u32 want, u32 goal);
    void extend(Fork& f, u32 blocks, u32 wanted);
    void release(const std::vector<Extent>& e);
    static std::vector<Extent> cut(std::vector<Extent>& e, u32 keep);

    static Bytes catKey(u32 parent, std::u16string_view name);
    static Bytes extKey(u32 id, u8 type, u32 block);
    std::optional<Found> thread(u32 id);
    Found record(u32 id);
    Found record(const Node& n);
    std::optional<Found> locate(u32 parent, std::u16string_view winName);
    Entry entry(const Key& k, const Bytes& rec);
    Info describe(const Bytes& rec);
    bool reserved(u32 parent, std::u16string_view name) const;
    u32 newId();
    void touchFolder(u32 id, int items, int folders);
    void removeRecord(const Found& f);
    void dropAttributes(u32 id);
    std::optional<Bytes> attribute(u32 id, std::u16string_view name);

    NodePtr openLocked(u32 id);
    void closeLocked(const NodePtr& n);
    void saveNode(Node& n);
    void ensure(Node& n, u64 bytes, bool exact);
    void zero(Node& n, u64 from, u64 to);
    void rawData(const Fork& f, u64 off, u8* buf, size_t len, bool write);
    struct Index {
        std::unordered_map<std::u16string, std::u16string> byShown;   // case-folded shown name -> stored name
        std::unordered_map<std::u16string, std::u16string> renamed;   // stored name -> shown name, where they collide
    };
    Index& index(u32 folder);
    std::u16string shownName(u32 folder, const std::u16string& name);
    void indexAdd(u32 folder, const std::u16string& name);
    void indexDrop(u32 folder, const std::u16string& name);
    static u32 now();

    DevicePtr dev_;
    std::shared_mutex mutex_;
    std::unique_ptr<MetaCache> cache_;
    std::unique_ptr<Journal> journal_;
    BTree extents_, catalog_, attributes_;
    Fork bitmap_;
    u8 vh_[512];
    u32 headerBlock_ = 512;   // size of the block in which macOS reads and logs the volume header
    u8 onDisk_[512];           // the header as last seen on the disk, to notice changes made elsewhere
    u32 blockSize_ = 0, totalBlocks_ = 0, freeBlocks_ = 0;
    u64 altOffset_ = 0;
    bool readOnly_ = false, caseSensitive_ = false, replayed_ = false, writing_ = false, failed_ = false, mounted_ = false;
    std::string roReason_;
    bool vhDirty_ = false, altDirty_ = false, dataDirty_ = false;
    std::map<u32, u32> freed_, opFreed_;   // freed but not yet durable, so not reusable
    std::unordered_map<u32, NodePtr> nodes_;
    std::unordered_set<u32> dirtyNodes_;
    std::unordered_map<u32, Index> index_;
    u32 privateFiles_ = 0, privateDirs_ = 0;
};
}  // namespace hfs
