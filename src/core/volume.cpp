#include "volume.h"
#include <algorithm>
#include <bit>
#include <ctime>

namespace hfs {
namespace {
// Volume header fields
constexpr size_t vhAttr = 4, vhVersion = 8, vhJournal = 12, vhModify = 20, vhFiles = 32, vhFolders = 36, vhBlock = 40,
                 vhTotal = 44, vhFree = 48, vhNextAlloc = 52, vhNextId = 64, vhWrites = 68, vhBitmap = 112, vhExtents = 192,
                 vhCatalog = 272, vhAttrs = 352;
constexpr u32 aHwLock = 1u << 7, aClean = 1u << 8, aBootBad = 1u << 11, aIdsReused = 1u << 12, aJournaled = 1u << 13,
              aBad = 1u << 14, aSwLock = 1u << 15, aExpandedTimes = 1u << 29, aProtected = 1u << 30;
constexpr u32 kHFSJ = 0x4846534A, k10_0 = 0x31302E30;

// Catalog record fields
constexpr size_t rFlags = 2, rValence = 4, rId = 8, rCreate = 12, rModify = 16, rChange = 20, rAccess = 24,
                 rAdmin = 40, rOwnerFlags = 41, rMode = 42, rSpecial = 44, rFinder = 48, rFolderCount = 84, rData = 88, rRsrc = 168;
constexpr u16 fLocked = 1, fThread = 2, fFolderCount = 0x10, fLinkChain = 0x20;
constexpr u16 tFolder = 1, tFile = 2, tFolderThread = 3, tFileThread = 4;
constexpr u16 kInvisible = 0x4000;
constexpr u8 ufImmutable = 2, ufCompressed = 0x20;
constexpr u32 kExtentsId = 3, kCatalogId = 4, kAttributesId = 8;

const std::u16string kPrivateFiles = std::u16string(4, u'\0') + u"HFS+ Private Data";
const std::u16string kPrivateDirs = u".HFS+ Private Directory Data\r";

int cmp32(u32 a, u32 b) { return a < b ? -1 : a > b; }
int cmpUnits(const u8* a, u32 n, const u8* b, u32 m) {
    int c = std::memcmp(a, b, 2 * size_t(std::min(n, m)));  // big-endian units order like bytes
    return c ? c : cmp32(n, m);
}
u32 nameLen(const u8* k, size_t at) { return std::min<u32>(be16(k + at), be16(k) + 2u > at + 2 ? (be16(k) + 2u - u32(at) - 2) / 2 : 0); }
int cmpCatalogBinary(const u8* a, const u8* b) {
    if (int c = cmp32(be32(a + 2), be32(b + 2))) return c;
    return cmpUnits(a + 8, nameLen(a, 6), b + 8, nameLen(b, 6));
}
int cmpCatalogFolded(const u8* a, const u8* b) {
    if (int c = cmp32(be32(a + 2), be32(b + 2))) return c;
    return compareFolded(a + 8, nameLen(a, 6), b + 8, nameLen(b, 6));
}
int cmpExtents(const u8* a, const u8* b) {
    if (int c = cmp32(be32(a + 4), be32(b + 4))) return c;
    if (a[2] != b[2]) return a[2] < b[2] ? -1 : 1;
    return cmp32(be32(a + 8), be32(b + 8));
}
int cmpAttributes(const u8* a, const u8* b) {
    if (int c = cmp32(be32(a + 4), be32(b + 4))) return c;
    if (int c = cmpUnits(a + 14, nameLen(a, 12), b + 14, nameLen(b, 12))) return c;
    return cmp32(be32(a + 8), be32(b + 8));
}
u64 blocksFor(u64 bytes, u32 bs) { return bytes / bs + (bytes % bs != 0); }
struct NeedCommit {};
}  // namespace

u32 Volume::now() { return u32(std::clamp<i64>(i64(std::time(nullptr)) + kMacEpoch, 0, 0xFFFFFFFFll)); }

// --- mounting --------------------------------------------------------------

Volume::Volume(DevicePtr dev, Options opt)
    : dev_(std::move(dev)), extents_(*this, kExtentsId), catalog_(*this, kCatalogId), attributes_(*this, kAttributesId) {
    if (dev_->size() < 8192) corrupt("volume is too small");
    dev_->read(1024, vh_, 512);
    u16 sig = be16(vh_), ver = be16(vh_ + 2);
    if (!((sig == 0x482B && ver == 4) || (sig == 0x4858 && ver == 5))) corrupt("not an HFS+ volume");
    u32 attrs = be32(vh_ + vhAttr);
    blockSize_ = be32(vh_ + vhBlock);
    totalBlocks_ = be32(vh_ + vhTotal);
    if (blockSize_ < 512 || blockSize_ > (1u << 26) || (blockSize_ & (blockSize_ - 1))) corrupt("block size is invalid");
    if (!totalBlocks_ || u64(totalBlocks_) * blockSize_ > dev_->size()) corrupt("volume is larger than its partition");
    altOffset_ = dev_->size() - 1024;
    cache_ = std::make_unique<MetaCache>(*dev_, std::min(blockSize_, 4096u));

    auto deny = [&](const char* why) { if (!readOnly_) { readOnly_ = true; roReason_ = why; } };
    if (opt.readOnly) deny("read-only access was requested");
    if (attrs & (aExpandedTimes | aProtected)) fail(Err::Unsupported, "this volume uses features this driver does not support");
    if (attrs & (aHwLock | aSwLock)) deny("the volume is locked");
    if (attrs & (aBad | aBootBad)) deny("macOS marked the volume as damaged; run First Aid on a Mac");

    if (attrs & aJournaled) {
        u8 jib[52];
        u64 at = u64(be32(vh_ + vhJournal)) * blockSize_;
        if (!at || at > dev_->size() - 512) corrupt("journal information is out of range");
        dev_->read(at, jib, sizeof jib);
        u32 flags = be32(jib);
        bool trusted = be32(vh_ + vhVersion) == kHFSJ;
        if (!(flags & 1)) {
            deny("the journal is on another disk");
            if (!(attrs & aClean)) fail(Err::Unsupported, "the volume was not ejected cleanly and its journal is on another disk");
        } else if (flags & 4) {
            deny("the journal has not been set up yet; connect the disk to a Mac once");
        } else {
            u64 joff = be64(jib + 36), jsize = be64(jib + 44);
            journal_ = std::make_unique<Journal>(*dev_, joff, jsize);
            if (!trusted && !(attrs & aClean)) deny("the volume was last used by software that ignores the journal; run First Aid on a Mac");
            if (trusted && !journal_->empty()) {
                replayed_ = true;
                if (readOnly_) {
                    // Apply the changes in memory only.
                    journal_->replay([&](u64 off, const u8* d, u32 n) {
                        while (n) {
                            u64 no = off / cache_->unit();
                            u32 in = u32(off % cache_->unit()), k = std::min(n, cache_->length(no) - in);
                            std::memcpy(cache_->modify(no) + in, d, k);
                            off += k; d += k; n -= k;
                        }
                    });
                } else {
                    journal_->replay([&](u64 off, const u8* d, u32 n) { dev_->write(off, d, n); });
                    dev_->flush();
                    journal_->checkpoint();
                    dev_->flush();
                }
            }
        }
    } else if (!(attrs & aClean)) {
        deny("the volume was not ejected cleanly and has no journal; run First Aid on a Mac");
    }
    loadState();
    caseSensitive_ = be16(vh_) == 0x4858 && catalog_.compareType() == 0xBC;
    if (u64 b = altOffset_ / blockSize_; b < totalBlocks_) {
        // The backup header shares its block with nothing else only if that block is reserved.
        u8 x;
        metaRead(bitmap_, b / 8, &x, 1);
        if (!(x & (0x80 >> (b % 8)))) altOffset_ = 0;
    }
    auto root = record(kRootId);
    if (be16(root.rec.data()) != tFolder) corrupt("root folder is missing");
    auto hiddenFolder = [&](const std::u16string& n) -> u32 {
        auto r = catalog_.find(catKey(kRootId, n));
        return r && r->size() >= 88 && be16(r->data()) == tFolder ? be32(r->data() + rId) : 0;
    };
    privateFiles_ = hiddenFolder(kPrivateFiles);
    privateDirs_ = hiddenFolder(kPrivateDirs);
    if (journal_ && !readOnly_) {
        // macOS reads the header before it replays the journal, and again after. It only notices
        // the replayed copy if that was logged as the same block that it reads: one physical
        // sector. Its own older transactions show which size that is.
        u32 n = journal_->lastBlockSize(1024);
        if (!n) n = dev_->physicalSector();
        if (n > blockSize_ || n > cache_->unit() || (n & (n - 1))) n = 512;
        headerBlock_ = std::max(n, journal_->unit());
    }
    dev_->read(1024, onDisk_, 512);
    mounted_ = true;
}
Volume::~Volume() {
    try { unmount(); } catch (...) {}
}

void Volume::loadState() {
    u32 unit = cache_->unit();
    std::memcpy(vh_, cache_->get(1024 / unit) + 1024 % unit, 512);
    freeBlocks_ = be32(vh_ + vhFree);
    if (freeBlocks_ > totalBlocks_) corrupt("free block count is invalid");
    if (be32(vh_ + vhTotal) != totalBlocks_ || be32(vh_ + vhBlock) != blockSize_) corrupt("volume geometry changed");
    bitmap_ = parseFork(vh_ + vhBitmap);
    extents_.load(parseFork(vh_ + vhExtents));
    if (!extents_.present()) corrupt("extents file is missing");
    extents_.setCompare(cmpExtents);
    loadOverflow(6, 0, bitmap_);
    if (bitmap_.logical < (u64(totalBlocks_) + 7) / 8) corrupt("allocation file is too small");
    Fork c = parseFork(vh_ + vhCatalog);
    loadOverflow(kCatalogId, 0, c);
    catalog_.load(c);
    if (!catalog_.present()) corrupt("catalog is missing");
    bool binary = be16(vh_) == 0x4858 && catalog_.compareType() == 0xBC;
    catalog_.setCompare(binary ? cmpCatalogBinary : cmpCatalogFolded);
    Fork a = parseFork(vh_ + vhAttrs);
    loadOverflow(kAttributesId, 0, a);
    attributes_.load(a);
    attributes_.setCompare(cmpAttributes);
    vhDirty_ = altDirty_ = false;
}

// --- operations and commits --------------------------------------------------

void Volume::requireWritable() const {
    if (!mounted_) fail(Err::Io, "volume is not mounted");
    if (failed_) fail(Err::Io, "an earlier write failed; reconnect the disk");
    if (readOnly_) fail(Err::ReadOnly, "volume is read-only: " + roReason_);
}

// Runs one metadata change. Either all of it lands in the cache or none of it does.
template <class F> void Volume::op(F&& body) {
    requireWritable();
    if (!writing_) beginWriting();
    u64 cap = journal_ ? journal_->capacity() : 64u << 20;
    if (cache_->dirtyBytes() > std::min<u64>(cap / 4, 8u << 20)) commit();
    for (int attempt = 0;; attempt++) {
        cache_->begin();
        opFreed_.clear();
        auto undo = [&] {
            cache_->rollback();
            opFreed_.clear();
            bool v = vhDirty_, a = altDirty_;
            loadState();
            vhDirty_ = v; altDirty_ = a;
        };
        try {
            body();
            flushState();
            if (cache_->dirtyBytes() > cap) fail(Err::NoSpace, "change is too large for this volume's journal");
        } catch (const NeedCommit&) {
            undo();
            if (attempt) fail(Err::NoSpace, "disk is full");
            commit();
            continue;
        } catch (...) {
            undo();
            throw;
        }
        cache_->end();
        freed_.insert(opFreed_.begin(), opFreed_.end());
        opFreed_.clear();
        return;
    }
}

void Volume::flushState() {
    extents_.flushHeader();
    catalog_.flushHeader();
    attributes_.flushHeader();
    put32(vh_ + vhFree, freeBlocks_);
    u32 unit = cache_->unit();
    if (std::memcmp(cache_->get(1024 / unit) + 1024 % unit, vh_, 512)) {
        std::memcpy(cache_->modify(1024 / unit) + 1024 % unit, vh_, 512);
        vhDirty_ = true;
    }
}

void Volume::writeHeaders(bool clean) {
    u32 a = be32(vh_ + vhAttr);
    put32(vh_ + vhAttr, clean ? a | aClean : a & ~aClean);
    put32(vh_ + vhVersion, journal_ ? kHFSJ : k10_0);
    put32(vh_ + vhModify, now());
    put32(vh_ + vhWrites, be32(vh_ + vhWrites) + 1);
    flushState();
    if (altOffset_ && (altDirty_ || clean)) {
        u64 no = altOffset_ / cache_->unit();
        u32 in = u32(altOffset_ % cache_->unit());
        std::memcpy(cache_->modify(no) + in, vh_, 512);
        altDirty_ = false;
    }
}

void Volume::beginWriting() {
    // Nothing is written to a volume until something actually changes.
    if (journal_ && !journal_->empty()) { journal_->checkpoint(); dev_->flush(); }
    writing_ = true;
    writeHeaders(false);
    commit();
}

void Volume::commit() {
    if (failed_) fail(Err::Io, "an earlier write failed; reconnect the disk");
    if (readOnly_ || !writing_) return;
    try {
        std::vector<u32> ids(dirtyNodes_.begin(), dirtyNodes_.end());
        for (u32 id : ids) if (auto it = nodes_.find(id); it != nodes_.end()) { saveNode(*it->second); it->second->dirty = false; }
        dirtyNodes_.clear();
        if (vhDirty_ || altDirty_) writeHeaders((be32(vh_ + vhAttr) & aClean) != 0);
        else flushState();
        auto dirty = cache_->dirty();
        if (dirty.empty()) {
            if (dataDirty_) dev_->flush();
            dataDirty_ = false;
            return;
        }
        // If the disk was used by another computer meanwhile (say, while this one slept),
        // what is in memory is out of date and writing it would destroy data.
        u8 current[512];
        dev_->read(1024, current, 512);
        if (std::memcmp(current, onDisk_, 512)) fail(Err::Io, "the disk was changed by another computer; eject and reconnect it");
        if (journal_) {
            std::vector<Journal::Block> blocks;
            blocks.reserve(dirty.size());
            for (auto& d : dirty) {
                u64 at = 1024 / headerBlock_ * headerBlock_;
                // Nothing else in the header's allocation block is ever used.
                if (d.off <= at && 1024 < d.off + d.len && headerBlock_ < d.len) blocks.push_back({at, d.data + (at - d.off), headerBlock_});
                else blocks.push_back({d.off, d.data, d.len});
            }
            journal_->append(blocks);   // also makes file data durable, before the metadata that refers to it
        } else {
            dev_->flush();
        }
        // Neighbouring units go out together.
        Bytes run;
        for (size_t i = 0; i < dirty.size();) {
            u64 off = dirty[i].off;
            run.clear();
            while (i < dirty.size() && dirty[i].off == off + run.size() && run.size() < (1u << 20)) {
                run.insert(run.end(), dirty[i].data, dirty[i].data + dirty[i].len);
                i++;
            }
            dev_->write(off, run.data(), run.size());
        }
        dev_->flush();
        std::memcpy(onDisk_, vh_, 512);
        if (journal_) journal_->checkpoint();
        cache_->markClean();
        freed_.clear();
        vhDirty_ = dataDirty_ = false;
    } catch (...) {
        // The journal still holds the last good state; stop before making anything worse.
        failed_ = true;
        throw;
    }
}

void Volume::sync() {
    Lock l(mutex_);
    commit();
}

void Volume::unmount() {
    Lock l(mutex_);
    if (!mounted_) return;
    if (!readOnly_ && !failed_) {
        auto open = nodes_;
        for (auto& [id, n] : open) { n->refs = 1; closeLocked(n); }
        if (writing_) {
            commit();
            writeHeaders(true);
            commit();
            dev_->flush();
        }
    }
    mounted_ = false;
}

// --- forks and allocation -----------------------------------------------------

Fork Volume::parseFork(const u8* p) const {
    Fork f;
    f.logical = be64(p);
    f.clump = be32(p + 8);
    f.blocks = be32(p + 12);
    u64 sum = 0;
    for (int i = 0; i < 8; i++) {
        Extent e{be32(p + 16 + 8 * i), be32(p + 20 + 8 * i)};
        if (!e.count) break;
        if (e.start >= totalBlocks_ || e.count > totalBlocks_ - e.start) corrupt("extent is outside the volume");
        f.ext.push_back(e);
        sum += e.count;
    }
    if (sum > f.blocks || f.logical > u64(f.blocks) * blockSize_) corrupt("fork size does not match its extents");
    return f;
}
void Volume::putFork(u8* p, const Fork& f, u64 logical) const {
    put64(p, logical);
    put32(p + 8, f.clump);
    put32(p + 12, f.blocks);
    for (size_t i = 0; i < 8; i++) {
        Extent e = i < f.ext.size() ? f.ext[i] : Extent{};
        put32(p + 16 + 8 * i, e.start);
        put32(p + 20 + 8 * i, e.count);
    }
}
Bytes Volume::extKey(u32 id, u8 type, u32 block) {
    Bytes k(12);
    put16(k.data(), 10);
    k[2] = type;
    put32(k.data() + 4, id);
    put32(k.data() + 8, block);
    return k;
}
void Volume::loadOverflow(u32 id, u8 type, Fork& f) {
    u64 have = 0;
    for (auto& e : f.ext) have += e.count;
    while (have < f.blocks) {
        auto r = extents_.find(extKey(id, type, u32(have)));
        if (!r || r->size() < 64) corrupt("extent record is missing for file " + std::to_string(id));
        u64 before = have;
        for (int i = 0; i < 8 && have < f.blocks; i++) {
            Extent e{be32(r->data() + 8 * i), be32(r->data() + 4 + 8 * i)};
            if (!e.count) break;
            if (e.start >= totalBlocks_ || e.count > totalBlocks_ - e.start) corrupt("extent is outside the volume");
            f.ext.push_back(e);
            have += e.count;
        }
        if (have == before) corrupt("extent record is empty");
    }
    if (have != f.blocks) corrupt("extents do not add up to the file size");
}
void Volume::saveOverflow(u32 id, u8 type, const std::vector<Extent>& was, const std::vector<Extent>& now) {
    auto pack = [](const std::vector<Extent>& e, size_t from) {
        Bytes b(64);
        for (size_t i = 0; i < 8 && from + i < e.size(); i++) { put32(&b[8 * i], e[from + i].start); put32(&b[8 * i + 4], e[from + i].count); }
        return b;
    };
    auto keys = [](const std::vector<Extent>& e) {
        std::vector<u32> k;
        u32 at = 0;
        for (size_t i = 0; i < e.size(); i++) { if (i >= 8 && i % 8 == 0) k.push_back(at); at += e[i].count; }
        return k;
    };
    auto a = keys(was), b = keys(now);
    size_t same = 0;
    while (same < a.size() && same < b.size() && a[same] == b[same] && pack(was, 8 * same + 8) == pack(now, 8 * same + 8)) same++;
    for (size_t i = same; i < a.size(); i++) extents_.erase(extKey(id, type, a[i]));
    for (size_t i = same; i < b.size(); i++) extents_.insert(extKey(id, type, b[i]), pack(now, 8 * i + 8));
}

void Volume::rawData(const Fork& f, u64 off, u8* buf, size_t len, bool write) {
    u64 base = 0;
    for (auto& e : f.ext) {
        if (!len) return;
        u64 span = u64(e.count) * blockSize_;
        if (off < base + span) {
            u64 in = off - base;
            size_t n = size_t(std::min<u64>(len, span - in));
            u64 at = u64(e.start) * blockSize_ + in;
            if (write) dev_->write(at, buf, n); else dev_->read(at, buf, n);
            buf += n; off += n; len -= n;
        }
        base += span;
    }
    if (len) corrupt("access past the end of a file's extents");
}
void Volume::metaRead(const Fork& f, u64 off, u8* dst, size_t len) {
    u32 unit = cache_->unit();
    u64 base = 0;
    for (auto& e : f.ext) {
        u64 span = u64(e.count) * blockSize_;
        while (len && off < base + span) {
            u64 at = u64(e.start) * blockSize_ + (off - base);
            size_t in = size_t(at % unit), n = size_t(std::min<u64>({len, unit - in, base + span - off}));
            std::memcpy(dst, cache_->get(at / unit) + in, n);
            dst += n; off += n; len -= n;
        }
        if (!len) return;
        base += span;
    }
    corrupt("metadata access past the end of its file");
}
void Volume::metaWrite(const Fork& f, u64 off, const u8* src, size_t len) {
    u32 unit = cache_->unit();
    u64 base = 0;
    for (auto& e : f.ext) {
        u64 span = u64(e.count) * blockSize_;
        while (len && off < base + span) {
            u64 at = u64(e.start) * blockSize_ + (off - base);
            size_t in = size_t(at % unit), n = size_t(std::min<u64>({len, unit - in, base + span - off}));
            if (std::memcmp(cache_->get(at / unit) + in, src, n)) std::memcpy(cache_->modify(at / unit) + in, src, n);
            src += n; off += n; len -= n;
        }
        if (!len) return;
        base += span;
    }
    corrupt("metadata access past the end of its file");
}
void Volume::metaGrow(u32 id, Fork& f, u64 minBytes) {
    Fork was = f;
    u32 want = u32(blocksFor(minBytes, blockSize_));
    // Whole nodes only, for volumes whose blocks are smaller than a node.
    u32 perNode = std::max<u32>(1, 32768 / blockSize_);
    want = (want + perNode - 1) / perNode * perNode;
    extend(f, want, want);
    if (id == kExtentsId && f.ext.size() > 8) fail(Err::NoSpace, "the extents file cannot grow further");
    f.logical = u64(f.blocks) * blockSize_;
    if (id != kExtentsId) saveOverflow(id, 0, was.ext, f.ext);
    size_t at = id == kExtentsId ? vhExtents : id == kCatalogId ? vhCatalog : vhAttrs;
    putFork(vh_ + at, f, f.logical);
    altDirty_ = true;
    // The new space is not referenced by anything durable yet, so it can be cleared directly.
    Bytes zeros(1u << 20);
    for (u64 o = was.logical; o < f.logical;) {
        size_t n = size_t(std::min<u64>(zeros.size(), f.logical - o));
        rawData(f, o, zeros.data(), n, true);
        o += n;
    }
    dataDirty_ = true;
}

void Volume::setBits(u32 start, u32 count, bool used) {
    if (!start || start >= totalBlocks_ || count > totalBlocks_ - start) corrupt("block range is outside the volume");
    u8 tmp[512];
    u64 b = start, end = u64(start) + count;
    while (b < end) {
        u64 byte = b / 8, chunk = byte / sizeof tmp * sizeof tmp;
        size_t have = size_t(std::min<u64>(sizeof tmp, bitmap_.logical - chunk));
        metaRead(bitmap_, chunk, tmp, have);
        u64 stop = std::min<u64>(end, (chunk + have) * 8);
        while (b < stop) {
            u8& x = tmp[b / 8 - chunk];
            if (b % 8 == 0 && stop - b >= 8) {
                if (x != (used ? 0 : 0xFF)) corrupt("allocation map disagrees with file extents");
                x = used ? 0xFF : 0;
                b += 8;
            } else {
                u8 m = u8(0x80 >> (b % 8));
                if (bool(x & m) == used) corrupt("allocation map disagrees with file extents");
                x ^= m;
                b++;
            }
        }
        metaWrite(bitmap_, chunk, tmp, have);
    }
}

// Finds the next run of free blocks in [from, limit), stopping once it is `want` long.
bool Volume::nextFree(u32 from, u32 limit, u32 want, Extent& out) {
    u8 tmp[4096];
    u64 loaded = ~u64(0);
    auto byteAt = [&](u64 i) -> u8 {
        u64 c = i / sizeof tmp;
        if (c != loaded) {
            metaRead(bitmap_, c * sizeof tmp, tmp, size_t(std::min<u64>(sizeof tmp, bitmap_.logical - c * sizeof tmp)));
            loaded = c;
        }
        return tmp[i % sizeof tmp];
    };
    u64 b = from;
    while (b < limit) {
        while (b < limit) {
            u8 x = byteAt(b / 8);
            if (x == 0xFF) { b = (b / 8 + 1) * 8; continue; }
            if (!(x & (0x80 >> (b % 8)))) break;
            b++;
        }
        if (b >= limit) return false;
        u64 e = b;
        while (e < limit && e - b < want) {
            u8 x = byteAt(e / 8);
            if (x == 0 && e % 8 == 0) { e += 8; continue; }
            if (x & (0x80 >> (e % 8))) break;
            e++;
        }
        e = std::min<u64>({e, limit, b + want});
        // Blocks freed since the last commit still belong to the state on disk.
        u64 skip = 0;
        for (auto* m : {&freed_, &opFreed_}) {
            auto it = m->lower_bound(u32(e));
            while (it != m->begin()) {
                --it;
                if (u64(it->first) + it->second <= b) break;
                if (it->first <= b) { skip = std::max(skip, u64(it->first) + it->second); e = b; }
                else e = std::min<u64>(e, it->first);
            }
        }
        if (skip) { b = skip; continue; }
        out = {u32(b), u32(e - b)};
        return true;
    }
    return false;
}

Extent Volume::allocate(u32 want, u32 goal) {
    Extent got{}, r;
    if (goal && goal < totalBlocks_ && nextFree(goal, u32(std::min<u64>(totalBlocks_, u64(goal) + want)), want, r) && r.start == goal) {
        got = r;
    } else {
        u32 hint = be32(vh_ + vhNextAlloc);
        if (!hint || hint >= totalBlocks_) hint = 1;
        int runs = 0;
        auto scan = [&](u32 from, u32 to) {
            while (from < to && nextFree(from, to, want, r)) {
                if (r.count > got.count) got = r;
                if (got.count >= want || (++runs > 4096 && got.count >= std::min(want, 256u))) return true;
                from = r.start + r.count;
            }
            return false;
        };
        if (!scan(hint, totalBlocks_)) scan(1, hint);
        if (!got.count) {
            if (!freed_.empty()) throw NeedCommit{};
            fail(Err::NoSpace, "disk is full");
        }
        put32(vh_ + vhNextAlloc, got.start + got.count < totalBlocks_ ? got.start + got.count : 1);
    }
    setBits(got.start, got.count, true);
    freeBlocks_ -= got.count;
    return got;
}
// Adds `blocks` blocks, and tries for `wanted` if that is more.
void Volume::extend(Fork& f, u32 blocks, u32 wanted) {
    wanted = std::max(blocks, wanted);
    u32 added = 0;
    while (added < blocks) {
        if (freeBlocks_ < blocks - added) {
            fail(Err::NoSpace, "disk is full");
        }
        u32 goal = f.ext.empty() ? 0 : f.ext.back().start + f.ext.back().count;
        Extent e = allocate(wanted - added, goal);
        if (!f.ext.empty() && goal == e.start) f.ext.back().count += e.count;
        else f.ext.push_back(e);
        f.blocks += e.count;
        added += e.count;
    }
}
void Volume::release(const std::vector<Extent>& es) {
    for (auto& e : es) {
        setBits(e.start, e.count, false);
        freeBlocks_ += e.count;
        opFreed_[e.start] = e.count;
    }
}
std::vector<Extent> Volume::cut(std::vector<Extent>& e, u32 keep) {
    std::vector<Extent> gone;
    u32 at = 0;
    for (size_t i = 0; i < e.size(); i++) {
        if (at + e[i].count > keep) {
            u32 k = keep - at;
            gone.push_back({e[i].start + k, e[i].count - k});
            for (size_t j = i + 1; j < e.size(); j++) gone.push_back(e[j]);
            e[i].count = k;
            e.resize(k ? i + 1 : i);
            break;
        }
        at += e[i].count;
    }
    return gone;
}

// --- catalog ---------------------------------------------------------------------

Bytes Volume::catKey(u32 parent, std::u16string_view name) {
    Bytes k(8 + 2 * name.size());
    put16(k.data(), u16(6 + 2 * name.size()));
    put32(k.data() + 2, parent);
    put16(k.data() + 6, u16(name.size()));
    for (size_t i = 0; i < name.size(); i++) put16(&k[8 + 2 * i], u16(name[i]));
    return k;
}
static std::u16string readName(const u8* p, size_t avail) {
    if (avail < 2) corrupt("catalog name is truncated");
    size_t n = be16(p);
    if (n > 255 || 2 + 2 * n > avail) corrupt("catalog name is too long");
    std::u16string s(n, u'\0');
    for (size_t i = 0; i < n; i++) s[i] = char16_t(be16(p + 2 + 2 * i));
    return s;
}
std::optional<Volume::Found> Volume::thread(u32 id) {
    auto t = catalog_.find(catKey(id, {}));
    if (!t) return std::nullopt;
    if (t->size() < 10 || (be16(t->data()) != tFolderThread && be16(t->data()) != tFileThread)) corrupt("catalog thread is invalid");
    return Found{{be32(t->data() + 4), readName(t->data() + 8, t->size() - 8)}, *t};
}
static void checkRecord(const Bytes& r) {
    u16 t = be16(r.data());
    if (!((t == tFolder && r.size() == 88) || (t == tFile && r.size() == 248))) corrupt("catalog record is invalid");
}
Volume::Found Volume::record(u32 id) {
    auto t = thread(id);
    if (!t) fail(Err::NotFound, "item no longer exists");
    auto r = catalog_.find(catKey(t->key.parent, t->key.name));
    if (!r) corrupt("catalog thread points nowhere");
    checkRecord(*r);
    if (be32(r->data() + rId) != id) corrupt("catalog thread points to the wrong item");
    return {t->key, std::move(*r)};
}
Volume::Found Volume::record(const Node& n) {
    auto r = catalog_.find(catKey(n.parent, n.name));
    if (!r) fail(Err::NotFound, "item no longer exists");
    checkRecord(*r);
    return {{n.parent, n.name}, std::move(*r)};
}
bool Volume::reserved(u32 parent, std::u16string_view name) const {
    if (parent != kRootId) return false;
    return name == kPrivateFiles || name == kPrivateDirs ||
           (journal_ && (name == u".journal" || name == u".journal_info_block"));
}

static bool isHardLink(const Bytes& r) {
    return be16(r.data()) == tFile && be32(r.data() + rFinder) == 0x686C6E6B && be32(r.data() + rFinder + 4) == 0x6866732B;
}
Info Volume::describe(const Bytes& r) {
    Info i;
    const u8* p = r.data();
    bool folder = be16(p) == tFolder;
    i.id = be32(p + rId);
    i.created = be32(p + rCreate);
    i.modified = be32(p + rModify);
    i.changed = be32(p + rChange);
    i.accessed = be32(p + rAccess);
    u16 mode = be16(p + rMode);
    i.kind = folder ? Kind::Folder : (mode & 0xF000) == 0xA000 ? Kind::Symlink : Kind::File;
    i.readOnly = !folder && ((p[rOwnerFlags] & ufImmutable) || (p[rAdmin] & ufImmutable) || (mode & 0xF000 && !(mode & 0222)));
    i.hidden = be16(p + rFinder + 8) & kInvisible;
    i.hardLink = be16(p + rFlags) & fLinkChain;
    if (!folder) {
        i.size = be64(p + rData);
        i.allocated = u64(be32(p + rData + 12)) * blockSize_;
        if (p[rOwnerFlags] & ufCompressed) {
            if (auto a = attribute(i.id, u"com.apple.decmpfs"); a && a->size() >= 16 && le32(a->data()) == 0x636D7066) {
                i.compressed = true;
                i.size = le64(a->data() + 8);
            }
        }
    }
    return i;
}
Entry Volume::entry(const Key& k, const Bytes& rec) {
    Entry e{k.parent, k.name, shownName(k.parent, k.name), {}};
    if (isHardLink(rec) && privateFiles_) {
        auto r = catalog_.find(catKey(privateFiles_, utf16("iNode" + std::to_string(be32(rec.data() + rSpecial)))));
        if (r) {
            checkRecord(*r);
            e.info = describe(*r);
            e.info.hardLink = true;
        }
    }
    if (!e.info.id) e.info = describe(rec);
    if (auto it = nodes_.find(e.info.id); it != nodes_.end() && it->second->kind != Kind::Folder && !it->second->compressed) {
        e.info.size = it->second->size;
        e.info.allocated = u64(it->second->data.blocks) * blockSize_;
        if (it->second->dirty) e.info.modified = it->second->modified;
    }
    return e;
}

// Windows ignores case, so names that differ only in case would be treated as one file and
// their cached contents mixed up. All but the first get the item's ID added to the shown name.
Volume::Index& Volume::index(u32 folder) {
    auto it = index_.find(folder);
    if (it != index_.end()) return it->second;
    if (index_.size() >= 1024) index_.clear();
    Index m;
    for (auto c = catalog_.lowerBound(catKey(folder, {})); c.valid() && be32(c.key() + 2) == folder; c.next()) {
        auto [p, len] = c.data();
        u16 t = be16(p);
        if ((t != tFolder && t != tFile) || len < 88) continue;
        auto n = readName(c.key() + 6, be16(c.key()) - 4u);
        if (reserved(folder, n)) continue;
        auto shown = toWindows(n);
        if (!m.byShown.emplace(foldCase(shown), n).second) {
            size_t dot = shown.rfind(u'.');
            shown.insert(dot == std::u16string::npos || dot == 0 ? shown.size() : dot, u"~" + utf16(std::to_string(be32(p + rId))));
            m.byShown.emplace(foldCase(shown), n);
            m.renamed.emplace(n, shown);
        }
    }
    return index_.emplace(folder, std::move(m)).first->second;
}
std::u16string Volume::shownName(u32 folder, const std::u16string& name) {
    auto& m = index(folder);
    auto it = m.renamed.find(name);
    return it == m.renamed.end() ? toWindows(name) : it->second;
}
void Volume::indexAdd(u32 folder, const std::u16string& name) {
    if (auto it = index_.find(folder); it != index_.end()) it->second.byShown.emplace(foldCase(toWindows(name)), name);
}
void Volume::indexDrop(u32 folder, const std::u16string& name) {
    auto it = index_.find(folder);
    if (it == index_.end()) return;
    it->second.byShown.erase(foldCase(shownName(folder, name)));
    it->second.renamed.erase(name);
}

std::optional<Volume::Found> Volume::locate(u32 parent, std::u16string_view win) {
    auto& m = index(parent);
    auto it = m.byShown.find(foldCase(win));
    if (it == m.byShown.end()) it = m.byShown.find(foldCase(toWindows(toDisk(win))));  // other Unicode spelling
    if (it == m.byShown.end()) return std::nullopt;
    auto r = catalog_.find(catKey(parent, it->second));
    if (!r) corrupt("catalog changed unexpectedly");
    checkRecord(*r);
    return Found{{parent, it->second}, std::move(*r)};
}

std::optional<Entry> Volume::lookup(u32 parent, std::u16string_view name) {
    Lock l(mutex_);
    auto f = locate(parent, name);
    if (!f) return std::nullopt;
    return entry(f->key, f->rec);
}
std::vector<Entry> Volume::list(u32 folder) {
    Lock l(mutex_);
    std::vector<Entry> out;
    for (auto c = catalog_.lowerBound(catKey(folder, {})); c.valid() && be32(c.key() + 2) == folder; c.next()) {
        auto [p, n] = c.data();
        u16 t = be16(p);
        if (t != tFolder && t != tFile) continue;
        Key k{folder, readName(c.key() + 6, be16(c.key()) - 4u)};
        if (reserved(folder, k.name)) continue;
        Bytes r(p, p + n);
        checkRecord(r);
        out.push_back(entry(k, r));
    }
    return out;
}
std::u16string Volume::label() {
    Lock l(mutex_);
    return record(kRootId).key.name;
}
Stats Volume::stats() {
    Lock l(mutex_);
    return {u64(totalBlocks_) * blockSize_, u64(freeBlocks_) * blockSize_, be32(vh_ + vhFiles), be32(vh_ + vhFolders), blockSize_};
}

std::optional<Bytes> Volume::attribute(u32 id, std::u16string_view name) {
    if (!attributes_.present()) return std::nullopt;
    Bytes k(14 + 2 * name.size());
    put16(k.data(), u16(12 + 2 * name.size()));
    put32(k.data() + 4, id);
    put16(k.data() + 12, u16(name.size()));
    for (size_t i = 0; i < name.size(); i++) put16(&k[14 + 2 * i], u16(name[i]));
    auto r = attributes_.find(k);
    if (!r || r->size() < 16 || be32(r->data()) != 0x10) return std::nullopt;
    u32 n = be32(r->data() + 12);
    if (n > r->size() - 16) corrupt("attribute is truncated");
    return Bytes(r->begin() + 16, r->begin() + 16 + n);
}

// --- open files --------------------------------------------------------------------

NodePtr Volume::openLocked(u32 id) {
    if (auto it = nodes_.find(id); it != nodes_.end()) { it->second->refs++; return it->second; }
    Found f = record(id);
    auto n = std::make_shared<Node>();
    Info i = describe(f.rec);
    n->id = id;
    n->parent = f.key.parent;
    n->name = f.key.name;
    n->kind = i.kind;
    n->hardLink = i.hardLink || (privateFiles_ && f.key.parent == privateFiles_);
    n->compressed = i.compressed;
    if (n->kind != Kind::Folder) {
        n->data = parseFork(f.rec.data() + rData);
        loadOverflow(id, 0, n->data);
        n->size = i.size;
        n->valid = n->data.logical;
        n->modified = i.modified;
    }
    n->refs = 1;
    nodes_[id] = n;
    return n;
}
NodePtr Volume::open(u32 id) {
    Lock l(mutex_);
    if (!mounted_) fail(Err::Io, "volume is not mounted");
    return openLocked(id);
}
void Volume::closeLocked(const NodePtr& n) {
    if (--n->refs > 0) return;
    struct Drop { Volume& v; const NodePtr& n; ~Drop() { v.dirtyNodes_.erase(n->id); if (auto it = v.nodes_.find(n->id); it != v.nodes_.end() && it->second == n) v.nodes_.erase(it); } };
    Drop drop{*this, n};
    if (n->deleted || n->kind == Kind::Folder || readOnly_ || failed_) return;
    if (n->valid < n->size && !n->compressed) zero(*n, n->valid, n->size);
    u32 need = u32(blocksFor(n->size, blockSize_));
    if (!n->compressed && need < n->data.blocks) {
        Fork f;
        op([&] {
            f = n->data;
            auto gone = cut(f.ext, need);
            f.blocks = need;
            release(gone);
            saveOverflow(n->id, 0, n->data.ext, f.ext);
            Found r = record(*n);
            putFork(r.rec.data() + rData, f, n->size);
            catalog_.replace(catKey(n->parent, n->name), r.rec);
        });
        n->data = std::move(f);
    }
    if (n->dirty) op([&] { saveNode(*n); });
    n->dirty = false;
}
void Volume::close(const NodePtr& n) {
    Lock l(mutex_);
    if (mounted_) closeLocked(n);
}

// Puts sizes and dates that changed in memory into the catalog.
void Volume::saveNode(Node& n) {
    if (!n.dirty || n.deleted) return;
    Found r = record(n);
    putFork(r.rec.data() + rData, n.data, std::min(n.size, n.valid));
    put32(r.rec.data() + rModify, n.modified);
    put32(r.rec.data() + rChange, now());
    catalog_.replace(catKey(n.parent, n.name), r.rec);
}
Entry Volume::entryOf(const NodePtr& n) {
    Lock l(mutex_);
    if (n->deleted) {
        Entry e{n->parent, n->name, {}, {}};
        e.info.id = n->id;
        e.info.kind = n->kind;
        return e;
    }
    Found f = record(*n);
    Entry e = entry(f.key, f.rec);
    e.info.hardLink |= n->hardLink;
    return e;
}
Info Volume::info(const NodePtr& n) { return entryOf(n).info; }
u32 Volume::parentOf(u32 id) {
    Lock l(mutex_);
    auto t = thread(id);
    if (!t) fail(Err::NotFound, "item no longer exists");
    return t->key.parent;
}

size_t Volume::read(const NodePtr& n, u64 off, void* buf, size_t len) {
    std::shared_lock l(mutex_);
    if (n->kind == Kind::Folder) fail(Err::IsDir, "is a folder");
    if (n->compressed) fail(Err::Unsupported, "file uses Apple's transparent compression");
    if (off >= n->size) return 0;
    len = size_t(std::min<u64>(len, n->size - off));
    size_t real = off < n->valid ? size_t(std::min<u64>(len, n->valid - off)) : 0;
    if (real) rawData(n->data, off, static_cast<u8*>(buf), real, false);
    std::memset(static_cast<u8*>(buf) + real, 0, len - real);
    return len;
}

// Makes sure the file owns enough blocks for `bytes`.
void Volume::ensure(Node& n, u64 bytes, bool exact) {
    u64 need = blocksFor(bytes, blockSize_);
    if (need <= n.data.blocks) return;
    if (need > totalBlocks_) fail(Err::NoSpace, "disk is full");
    u32 add = u32(need - n.data.blocks), extra = 0;
    // Growing files get spare room so they stay in few pieces; it is returned on close.
    if (!exact && need > 16) extra = u32(std::min<u64>(need / 4, (64u << 20) / blockSize_));
    if (u64(extra) * 10 > freeBlocks_) extra = 0;
    Fork f;
    op([&] {
        f = n.data;
        extend(f, add, add + extra);
        saveOverflow(n.id, 0, n.data.ext, f.ext);
        Found r = record(n);
        putFork(r.rec.data() + rData, f, std::min(n.size, n.valid));
        catalog_.replace(catKey(n.parent, n.name), r.rec);
    });
    n.data = std::move(f);
}
void Volume::zero(Node& n, u64 from, u64 to) {
    ensure(n, to, true);
    Bytes z(size_t(std::min<u64>(1u << 20, to - from)));
    while (from < to) {
        size_t k = size_t(std::min<u64>(z.size(), to - from));
        rawData(n.data, from, z.data(), k, true);
        from += k;
    }
    n.valid = std::max(n.valid, to);
    n.dirty = true;
    dirtyNodes_.insert(n.id);
    dataDirty_ = true;
}
size_t Volume::write(const NodePtr& n, u64 off, const void* buf, size_t len, Write mode) {
    Lock l(mutex_);
    requireWritable();
    if (n->kind == Kind::Folder) fail(Err::IsDir, "is a folder");
    if (n->compressed) fail(Err::Unsupported, "file uses Apple's transparent compression");
    if (n->deleted || !len) return len;
    if (mode == Write::Append) off = n->size;
    if (mode == Write::WithinSize) {
        if (off >= n->size) return 0;
        len = size_t(std::min<u64>(len, n->size - off));
    }
    if (off > (u64(1) << 60)) fail(Err::Invalid, "offset is too large");
    if (!writing_) beginWriting();
    u64 end = off + len;
    if (off > n->valid) zero(*n, n->valid, off);
    ensure(*n, std::max(end, n->size), end <= n->size);
    rawData(n->data, off, static_cast<u8*>(const_cast<void*>(buf)), len, true);
    n->valid = std::max(n->valid, end);
    n->size = std::max(n->size, end);
    n->modified = now();
    n->dirty = true;
    dirtyNodes_.insert(n->id);
    dataDirty_ = true;
    return len;
}
void Volume::resize(const NodePtr& n, u64 size) {
    Lock l(mutex_);
    requireWritable();
    if (n->kind == Kind::Folder) fail(Err::IsDir, "is a folder");
    if (n->compressed) fail(Err::Unsupported, "file uses Apple's transparent compression");
    if (n->deleted || size == n->size) return;
    if (size > n->size) {
        ensure(*n, size, false);
    } else {
        u32 keep = u32(blocksFor(size, blockSize_));
        Fork f;
        op([&] {
            f = n->data;
            if (keep < f.blocks) {
                auto gone = cut(f.ext, keep);
                f.blocks = keep;
                release(gone);
                saveOverflow(n->id, 0, n->data.ext, f.ext);
            }
            Found r = record(*n);
            putFork(r.rec.data() + rData, f, std::min(size, n->valid));
            catalog_.replace(catKey(n->parent, n->name), r.rec);
        });
        n->data = std::move(f);
        n->valid = std::min(n->valid, size);
    }
    n->size = size;
    n->modified = now();
    n->dirty = true;
    dirtyNodes_.insert(n->id);
}
void Volume::setInfo(const NodePtr& n, const Change& c) {
    Lock l(mutex_);
    requireWritable();
    if (n->deleted) return;
    op([&] {
        Found f = record(*n);
        u8* p = f.rec.data();
        if (c.created) put32(p + rCreate, *c.created);
        if (c.modified) put32(p + rModify, *c.modified);
        if (c.accessed) put32(p + rAccess, *c.accessed);
        if (c.readOnly && n->kind == Kind::File) {
            // Uses permission bits: a Finder "locked" flag would stop macOS from deleting the file.
            u16 mode = be16(p + rMode);
            if (!(mode & 0xF000)) mode = 0100644;
            put16(p + rMode, *c.readOnly ? u16(mode & ~0222) : u16(mode | 0200));
            if (!*c.readOnly) { p[rOwnerFlags] &= u8(~ufImmutable); put16(p + rFlags, be16(p + rFlags) & u16(~fLocked)); }
        }
        if (c.hidden) {
            u16 ff = be16(p + rFinder + 8);
            put16(p + rFinder + 8, *c.hidden ? u16(ff | kInvisible) : u16(ff & ~kInvisible));
        }
        put32(p + rChange, now());
        catalog_.replace(catKey(n->parent, n->name), f.rec);
    });
    if (c.modified) n->modified = *c.modified;
}

std::string Volume::readLink(u32 id) {
    Lock l(mutex_);
    NodePtr n = openLocked(id);
    std::string s;
    bool ok = n->kind == Kind::Symlink && !n->compressed && n->valid <= 4096;
    if (ok) {
        s.resize(size_t(n->valid));
        rawData(n->data, 0, reinterpret_cast<u8*>(s.data()), s.size(), false);
    }
    if (--n->refs == 0) nodes_.erase(id);
    if (!ok) fail(Err::Invalid, "not a readable symbolic link");
    return s;
}

// --- creating, deleting, renaming -----------------------------------------------------

u32 Volume::newId() {
    for (int tries = 0; tries < 1000000; tries++) {
        u32 id = be32(vh_ + vhNextId);
        bool wrapped = be32(vh_ + vhAttr) & aIdsReused;
        if (id < 16) corrupt("next catalog ID is invalid");
        if (id == 0xFFFFFFFF) { put32(vh_ + vhNextId, 16); put32(vh_ + vhAttr, be32(vh_ + vhAttr) | aIdsReused); }
        else put32(vh_ + vhNextId, id + 1);
        if (!catalog_.find(catKey(id, {}))) {
            if (!wrapped) return id;
            auto c = catalog_.lowerBound(catKey(id, {}));
            if (!c.valid() || be32(c.key() + 2) != id) return id;
        }
    }
    fail(Err::NoSpace, "no free catalog IDs");
}
void Volume::touchFolder(u32 id, int items, int folders) {
    Found f = record(id);
    u8* p = f.rec.data();
    if (be16(p) != tFolder) fail(Err::NotDir, "parent is not a folder");
    u32 v = be32(p + rValence);
    if (items < 0 && v < u32(-items)) corrupt("folder item count is wrong");
    put32(p + rValence, v + u32(items));
    if (be16(p + rFlags) & fFolderCount) {
        u32 c = be32(p + rFolderCount);
        if (folders < 0 && c < u32(-folders)) corrupt("subfolder count is wrong");
        put32(p + rFolderCount, c + u32(folders));
    }
    put32(p + rModify, now());
    put32(p + rChange, now());
    catalog_.replace(catKey(f.key.parent, f.key.name), f.rec);
}
static void checkName(const std::u16string& n) {
    if (n.empty() || n == u"." || n == u"..") fail(Err::Invalid, "invalid name");
    if (n.size() > 255) fail(Err::NameTooLong, "name is too long");
    for (char16_t c : n) if (c == ':') fail(Err::Invalid, "invalid character in name");
}
static Bytes threadRecord(bool folder, u32 parent, const std::u16string& name) {
    Bytes t(10 + 2 * name.size());
    put16(t.data(), folder ? tFolderThread : tFileThread);
    put32(t.data() + 4, parent);
    put16(t.data() + 8, u16(name.size()));
    for (size_t i = 0; i < name.size(); i++) put16(&t[10 + 2 * i], u16(name[i]));
    return t;
}

u32 Volume::create(u32 parent, std::u16string_view win, bool folder) {
    Lock l(mutex_);
    requireWritable();
    std::u16string name = toDisk(win);
    checkName(name);
    if (reserved(parent, name)) fail(Err::Access, "name is reserved");
    if (locate(parent, win)) fail(Err::Exists, "name already exists");
    u32 id = 0;
    op([&] {
        Found up = record(parent);
        if (be16(up.rec.data()) != tFolder) fail(Err::NotDir, "parent is not a folder");
        id = newId();
        Bytes r(folder ? 88 : 248);
        u8* p = r.data();
        u32 t = now();
        put16(p, folder ? tFolder : tFile);
        put16(p + rFlags, folder ? (be16(vh_) == 0x4858 ? fFolderCount : u16(0)) : fThread);
        put32(p + rId, id);
        for (size_t o : {rCreate, rModify, rChange, rAccess}) put32(p + o, t);
        std::memcpy(p + 32, up.rec.data() + 32, 8);  // same owner and group as the folder
        put16(p + rMode, folder ? 0040755 : 0100644);
        catalog_.insert(catKey(id, {}), threadRecord(folder, parent, name));
        catalog_.insert(catKey(parent, name), r);
        touchFolder(parent, 1, folder ? 1 : 0);
        size_t c = folder ? vhFolders : vhFiles;
        put32(vh_ + c, be32(vh_ + c) + 1);
    });
    indexAdd(parent, name);
    return id;
}

void Volume::dropAttributes(u32 id) {
    if (!attributes_.present()) return;
    Bytes from(14);
    put16(from.data(), 12);
    put32(from.data() + 4, id);
    std::vector<Bytes> keys;
    std::vector<Extent> blocks;
    for (auto c = attributes_.lowerBound(from); c.valid() && be32(c.key() + 4) == id; c.next()) {
        keys.emplace_back(c.key(), c.key() + 2 + be16(c.key()));
        auto [p, n] = c.data();
        u32 t = n >= 4 ? be32(p) : 0;
        if ((t == 0x20 && n < 88) || (t == 0x30 && n < 72) || (t != 0x10 && t != 0x20 && t != 0x30)) corrupt("attribute record is invalid");
        if (t == 0x10) continue;
        const u8* e = p + (t == 0x20 ? 24 : 8);
        for (int i = 0; i < 8 && be32(e + 8 * i + 4); i++) blocks.push_back({be32(e + 8 * i), be32(e + 8 * i + 4)});
    }
    for (auto& k : keys) attributes_.erase(k);
    release(blocks);
}

void Volume::removeRecord(const Found& f) {
    const u8* p = f.rec.data();
    bool folder = be16(p) == tFolder;
    u32 id = be32(p + rId);
    if (!folder) {
        for (u8 type : {u8(0), u8(0xFF)}) {
            Fork k = parseFork(p + (type ? rRsrc : rData));
            loadOverflow(id, type, k);
            release(k.ext);
            saveOverflow(id, type, k.ext, {});
        }
    }
    dropAttributes(id);
    catalog_.erase(catKey(f.key.parent, f.key.name));
    if (catalog_.find(catKey(id, {}))) catalog_.erase(catKey(id, {}));
    touchFolder(f.key.parent, -1, folder ? -1 : 0);
    size_t c = folder ? vhFolders : vhFiles;
    put32(vh_ + c, be32(vh_ + c) - 1);
}
static void checkRemovable(const Bytes& rec, bool node) {
    const u8* p = rec.data();
    if (node || isHardLink(rec) || (be16(p + rFlags) & fLinkChain)) fail(Err::Unsupported, "hard links can only be changed on a Mac");
    if (be16(p) == tFolder && be32(p + rValence)) fail(Err::NotEmpty, "folder is not empty");
}
void Volume::checkDelete(const NodePtr& n) {
    Lock l(mutex_);
    requireWritable();
    if (n->id == kRootId) fail(Err::Access, "cannot delete the root folder");
    if (!n->deleted) checkRemovable(record(*n).rec, n->hardLink);
}
void Volume::remove(const NodePtr& n) {
    Lock l(mutex_);
    requireWritable();
    if (n->deleted) return;
    if (n->id == kRootId) fail(Err::Access, "cannot delete the root folder");
    op([&] {
        saveNode(*n);   // the record must match what the file owns before its blocks are released
        Found f = record(*n);
        checkRemovable(f.rec, n->hardLink);
        removeRecord(f);
    });
    n->deleted = true;
    n->dirty = false;
    dirtyNodes_.erase(n->id);
    nodes_.erase(n->id);
    index_.erase(n->id);
    indexDrop(n->parent, n->name);
}
void Volume::rename(const NodePtr& n, u32 newParent, std::u16string_view win, bool replace) {
    Lock l(mutex_);
    requireWritable();
    if (n->deleted) fail(Err::NotFound, "item was deleted");
    if (n->id == kRootId) fail(Err::Access, "cannot rename the root folder");
    std::u16string name = toDisk(win);
    checkName(name);
    if (reserved(newParent, name)) fail(Err::Access, "name is reserved");
    if (n->parent == newParent && n->name == name) return;
    auto target = locate(newParent, win);
    if (target && be32(target->rec.data() + rId) == n->id) target.reset();  // only the case changes
    NodePtr victim;
    if (target) {
        if (!replace) fail(Err::Exists, "name already exists");
        u32 tid = be32(target->rec.data() + rId);
        if (be16(target->rec.data()) == tFolder) fail(Err::Access, "cannot replace a folder");
        if (n->kind == Kind::Folder) fail(Err::Access, "cannot replace a file with a folder");
        checkRemovable(target->rec, false);
        // Windows may keep a closed file cached for a while; it no longer matters once replaced.
        if (auto it = nodes_.find(tid); it != nodes_.end()) victim = it->second;
    }
    if (n->hardLink) fail(Err::Unsupported, "hard links can only be changed on a Mac");
    if (n->kind == Kind::Folder)
        for (u32 up = newParent, depth = 0; up != kRootId;) {
            if (++depth > 4096) corrupt("folders are nested in a loop");
            if (up == n->id) fail(Err::Invalid, "cannot move a folder into itself");
            auto t = thread(up);
            if (!t) fail(Err::NotFound, "destination does not exist");
            up = t->key.parent;
        }
    op([&] {
        saveNode(*n);
        if (target) removeRecord(*target);   // its extents are always current in the catalog
        Found f = record(*n);
        if (isHardLink(f.rec) || (be16(f.rec.data() + rFlags) & fLinkChain)) fail(Err::Unsupported, "hard links can only be changed on a Mac");
        bool folder = n->kind == Kind::Folder;
        put32(f.rec.data() + rChange, now());
        catalog_.erase(catKey(n->parent, n->name));
        catalog_.insert(catKey(newParent, name), f.rec);
        if (catalog_.find(catKey(n->id, {}))) catalog_.erase(catKey(n->id, {}));
        catalog_.insert(catKey(n->id, {}), threadRecord(folder, newParent, name));
        if (newParent != n->parent) {
            touchFolder(n->parent, -1, folder ? -1 : 0);
            touchFolder(newParent, 1, folder ? 1 : 0);
        } else {
            touchFolder(newParent, 0, 0);
        }
    });
    if (victim) {
        victim->deleted = true;
        victim->dirty = false;
        dirtyNodes_.erase(victim->id);
        nodes_.erase(victim->id);
    }
    if (target) indexDrop(target->key.parent, target->key.name);
    indexDrop(n->parent, n->name);
    indexAdd(newParent, name);
    n->parent = newParent;
    n->name = name;
}

void Volume::verifyTrees() {
    Lock l(mutex_);
    extents_.verify();
    catalog_.verify();
    attributes_.verify();
}
}  // namespace hfs
