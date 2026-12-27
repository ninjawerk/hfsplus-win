#include "btree.h"
#include <algorithm>

namespace hfs {
namespace {
constexpr int kLeaf = 0xFF, kIndex = 0, kHeader = 1, kMap = 2;
constexpr u32 kBigKeys = 2, kVarIndex = 4;
constexpr size_t kDesc = 14;
size_t recKeyLen(const u8* k) { return 2 + size_t(be16(k)); }
}  // namespace

// --- reading ---------------------------------------------------------------

void BTree::load(const Fork& f) {
    fork_ = f;
    nodeSize_ = 0;
    maps_.clear();
    headerDirty_ = false;
    hint_ = 0;
    if (!f.logical) return;
    u8 h[512];
    if (f.logical < 512) corrupt("B-tree is too small");
    store_.metaRead(f, 0, h, sizeof h);
    const u8* r = h + kDesc;
    u16 ns = be16(r + 18);
    if (h[8] != kHeader || ns < 512 || ns > 32768 || (ns & (ns - 1))) corrupt("B-tree header is invalid");
    depth_ = be16(r);
    root_ = be32(r + 2);
    leafRecords_ = be32(r + 6);
    firstLeaf_ = be32(r + 10);
    lastLeaf_ = be32(r + 14);
    maxKey_ = be16(r + 20);
    total_ = be32(r + 22);
    free_ = be32(r + 26);
    clump_ = be32(r + 32);
    compareType_ = r[37];
    attrs_ = be32(r + 38);
    if (!(attrs_ & kBigKeys) || maxKey_ < 6 || size_t(maxKey_) + 2 + 4 > ns / 2u) corrupt("B-tree key format is not supported");
    if (!total_ || u64(total_) * ns > f.logical || free_ > total_ || root_ >= total_ || depth_ > 16 || (depth_ == 0) != (root_ == 0))
        corrupt("B-tree header counts are invalid");
    nodeSize_ = ns;
    loadMaps();
}

void BTree::loadMaps() {
    u64 covered = 0;
    u32 no = 0;
    while (true) {
        Bytes b(nodeSize_);
        store_.metaRead(fork_, u64(no) * nodeSize_, b.data(), nodeSize_);
        int idx = no ? 0 : 2;
        if (b[8] != (no ? kMap : kHeader) || count(b) < idx + 1) corrupt("B-tree map node is invalid");
        u32 from = offset(b, idx), to = offset(b, idx + 1);
        if (from < kDesc || to <= from || to > nodeSize_ - 2u * u32(count(b) + 1)) corrupt("B-tree map record is invalid");
        maps_.push_back({no, from, to - from});
        covered += u64(to - from) * 8;
        no = be32(b.data());
        if (!no) break;
        if (no >= total_ || maps_.size() > total_) corrupt("B-tree map chain is invalid");
    }
    if (covered < total_) corrupt("B-tree map is too short");
}

std::pair<const u8*, size_t> BTree::rec(const Bytes& b, int i) const {
    u16 a = offset(b, i);
    return {b.data() + a, size_t(offset(b, i + 1) - a)};
}
size_t BTree::keyArea(const u8* key, bool index) const {
    return index && !(attrs_ & kVarIndex) ? 2 + size_t(maxKey_) : recKeyLen(key);
}

void BTree::check(u32 no, const Bytes& b, int height) const {
    auto bad = [&](const char* w) { corrupt("B-tree " + std::to_string(id_) + " node " + std::to_string(no) + ": " + w); };
    int kind = b[8], n = count(b);
    if (kind != (height == 1 ? kLeaf : kIndex) || b[9] != height) bad("unexpected kind or height");
    if (n < 1 || kDesc + 2 * size_t(n + 1) > nodeSize_) bad("bad record count");
    u32 limit = nodeSize_ - 2 * u32(n + 1), prev = kDesc;
    if (offset(b, 0) != kDesc) bad("bad first offset");
    for (int i = 1; i <= n; i++) {
        u32 o = offset(b, i);
        if (o <= prev || o > limit || (o & 1)) bad("bad record offsets");
        const u8* k = b.data() + prev;
        if (o - prev < 4 || be16(k) > maxKey_ || be16(k) < 6) bad("bad key length");
        size_t ka = keyArea(k, height > 1);
        if (height > 1 ? ka + 4 != o - prev : ka >= o - prev) bad("bad record length");
        prev = o;
    }
}
BTree::Node BTree::read(u32 no, int height) {
    if (!no || no >= total_) corrupt("B-tree node number is out of range");
    Node n{no, Bytes(nodeSize_)};
    store_.metaRead(fork_, u64(no) * nodeSize_, n.buf.data(), nodeSize_);
    check(no, n.buf, height);
    return n;
}
void BTree::write(u32 no, const Bytes& b) { store_.metaWrite(fork_, u64(no) * nodeSize_, b.data(), nodeSize_); }

int BTree::upper(const Bytes& b, const u8* key) const {
    int lo = 0, hi = count(b);  // first record > key
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (cmp_(rec(b, m).first, key) <= 0) lo = m + 1; else hi = m;
    }
    return lo - 1;
}
BTree::Node BTree::descend(const u8* key, int height) {
    if (height < 1 || height > depth_) corrupt("B-tree depth is inconsistent");
    Node n = read(root_, depth_);
    for (int h = depth_; h > height; h--) {
        int i = std::max(0, upper(n.buf, key));
        auto [p, len] = rec(n.buf, i);
        n = read(be32(p + len - 4), h - 1);
    }
    return n;
}

const u8* BTree::Cursor::key() const { return t_->rec(buf_, idx_).first; }
std::pair<const u8*, size_t> BTree::Cursor::data() const {
    auto [p, n] = t_->rec(buf_, idx_);
    size_t k = recKeyLen(p);
    return {p + k, n - k};
}
void BTree::Cursor::next() {
    if (++idx_ < BTree::count(buf_)) return;
    u32 f = be32(buf_.data());
    if (!f) { idx_ = -1; return; }
    if (++steps_ > t_->total_) corrupt("B-tree leaf chain loops");
    Node n = t_->read(f, 1);
    if (t_->cmp_(t_->rec(buf_, count(buf_) - 1).first, t_->rec(n.buf, 0).first) >= 0) corrupt("B-tree leaves are out of order");
    buf_ = std::move(n.buf);
    node_ = f;
    idx_ = 0;
}
BTree::Cursor BTree::lowerBound(const Bytes& key) {
    Cursor c;
    c.t_ = this;
    if (!present() || !depth_) return c;
    Node n = descend(key.data(), 1);
    int i = upper(n.buf, key.data());
    if (i < 0 || cmp_(rec(n.buf, i).first, key.data()) != 0) i++;
    c.buf_ = std::move(n.buf);
    c.node_ = n.no;
    c.idx_ = i;
    if (i >= count(c.buf_)) { c.idx_ = count(c.buf_) - 1; c.next(); }
    return c;
}
std::optional<Bytes> BTree::find(const Bytes& key) {
    Cursor c = lowerBound(key);
    if (!c.valid() || cmp_(c.key(), key.data()) != 0) return std::nullopt;
    auto [p, n] = c.data();
    return Bytes(p, p + n);
}

// --- changing --------------------------------------------------------------

std::vector<BTree::Rec> BTree::records(const Bytes& b) const {
    std::vector<Rec> r;
    int n = count(b);
    r.reserve(size_t(n) + 1);
    for (int i = 0; i < n; i++) { auto [p, len] = rec(b, i); r.emplace_back(p, p + len); }
    return r;
}
bool BTree::fits(const std::vector<Rec>& r) const {
    size_t n = kDesc + 2;
    for (auto& x : r) n += x.size() + 2;
    return n <= nodeSize_;
}
void BTree::rebuild(Bytes& b, const std::vector<Rec>& r, size_t from, size_t to) const {
    std::fill(b.begin() + kDesc, b.end(), u8(0));
    put16(b.data() + 10, u16(to - from));
    size_t at = kDesc, slot = nodeSize_;
    for (size_t i = from; i < to; i++) {
        put16(b.data() + (slot -= 2), u16(at));
        std::memcpy(b.data() + at, r[i].data(), r[i].size());
        at += r[i].size();
    }
    put16(b.data() + (slot -= 2), u16(at));
}
Bytes BTree::indexRecord(const Bytes& r, u32 child) const {
    size_t k = recKeyLen(r.data()), area = keyArea(r.data(), true);
    Bytes out(area + 4);
    std::memcpy(out.data(), r.data(), k);
    put32(out.data() + area, child);
    return out;
}

// Writes new contents for a node, splitting it or removing it as needed, and keeps the
// parent levels consistent. oldFirst is the first record as it was before the change.
void BTree::store(Node& n, std::vector<Rec>& r, const Bytes& oldFirst) {
    int height = n.buf[9];
    bool isRoot = n.no == root_;
    if (r.empty()) {
        u32 f = be32(n.buf.data()), b = be32(n.buf.data() + 4);
        if (f) { Node x = read(f, height); put32(x.buf.data() + 4, b); write(f, x.buf); }
        if (b) { Node x = read(b, height); put32(x.buf.data(), f); write(b, x.buf); }
        if (height == 1) {
            if (firstLeaf_ == n.no) firstLeaf_ = f;
            if (lastLeaf_ == n.no) lastLeaf_ = b;
        }
        freeNode(n.no);
        if (isRoot) { root_ = 0; depth_ = 0; firstLeaf_ = lastLeaf_ = 0; }
        else removeIndex(height + 1, oldFirst, n.no);
        headerDirty_ = true;
        return;
    }
    bool firstChanged = !oldFirst.empty() && cmp_(oldFirst.data(), r[0].data()) != 0;
    if (fits(r)) {
        rebuild(n.buf, r, 0, r.size());
        write(n.no, n.buf);
        if (firstChanged && !isRoot) updateIndex(height + 1, oldFirst, n.no, indexRecord(r[0], n.no));
        return;
    }
    // Split. Filling the left node when appending keeps sequentially built trees compact.
    size_t bytes = 0, half = 0, cut = 0;
    for (auto& x : r) bytes += x.size() + 2;
    bool appending = height == 1 && n.no == lastLeaf_;
    size_t target = appending ? (nodeSize_ - kDesc - 2) * 9 / 10 : bytes / 2;
    while (cut + 1 < r.size() && half + r[cut].size() + 2 <= std::max<size_t>(target, r[0].size() + 2)) half += r[cut++].size() + 2;
    auto room = [&](size_t a, size_t b) { size_t s = kDesc + 2; for (size_t i = a; i < b; i++) s += r[i].size() + 2; return s <= nodeSize_; };
    while (cut > 1 && !room(0, cut)) cut--;
    while (cut + 1 < r.size() && !room(cut, r.size()) && room(0, cut + 1)) cut++;
    if (!cut || !room(0, cut) || !room(cut, r.size())) corrupt("B-tree record does not fit after a split");

    Node right{allocNode(), Bytes(nodeSize_)};
    u32 f = be32(n.buf.data());
    std::memcpy(right.buf.data(), n.buf.data(), kDesc);
    put32(right.buf.data() + 4, n.no);
    rebuild(right.buf, r, cut, r.size());
    put32(n.buf.data(), right.no);
    rebuild(n.buf, r, 0, cut);
    write(right.no, right.buf);
    write(n.no, n.buf);
    if (f) { Node x = read(f, height); put32(x.buf.data() + 4, right.no); write(f, x.buf); }
    if (height == 1 && lastLeaf_ == n.no) lastLeaf_ = right.no;
    headerDirty_ = true;

    if (isRoot) {
        Node top{allocNode(), Bytes(nodeSize_)};
        top.buf[8] = u8(kIndex);
        top.buf[9] = u8(height + 1);
        std::vector<Rec> two{indexRecord(r[0], n.no), indexRecord(r[cut], right.no)};
        rebuild(top.buf, two, 0, 2);
        write(top.no, top.buf);
        root_ = top.no;
        depth_++;
        return;
    }
    if (firstChanged) updateIndex(height + 1, oldFirst, n.no, indexRecord(r[0], n.no));
    insertAt(height + 1, indexRecord(r[cut], right.no));
}

void BTree::insertAt(int height, Rec r) {
    Node n = descend(r.data(), height);
    auto recs = records(n.buf);
    int i = upper(n.buf, r.data());
    if (i >= 0 && cmp_(recs[size_t(i)].data(), r.data()) == 0) {
        if (height > 1) corrupt("duplicate B-tree index key");
        fail(Err::Exists, "record already exists");
    }
    Bytes first = recs[0];
    recs.insert(recs.begin() + i + 1, std::move(r));
    store(n, recs, first);
}
void BTree::updateIndex(int height, const Bytes& oldKey, u32 child, const Bytes& newRec) {
    Node n = descend(oldKey.data(), height);
    auto recs = records(n.buf);
    int i = upper(n.buf, oldKey.data());
    if (i < 0 || be32(&recs[size_t(i)][recs[size_t(i)].size() - 4]) != child) corrupt("B-tree index does not match its child");
    Bytes first = recs[0];
    recs[size_t(i)] = newRec;
    store(n, recs, first);
}
void BTree::removeIndex(int height, const Bytes& oldKey, u32 child) {
    Node n = descend(oldKey.data(), height);
    auto recs = records(n.buf);
    int i = upper(n.buf, oldKey.data());
    if (i < 0 || be32(&recs[size_t(i)][recs[size_t(i)].size() - 4]) != child) corrupt("B-tree index does not match its child");
    Bytes first = recs[0];
    recs.erase(recs.begin() + i);
    store(n, recs, first);
}
void BTree::collapse() {
    while (depth_ > 1) {
        Node n = read(root_, depth_);
        if (count(n.buf) != 1) return;
        auto [p, len] = rec(n.buf, 0);
        u32 child = be32(p + len - 4);
        freeNode(root_);
        root_ = child;
        depth_--;
        headerDirty_ = true;
    }
}

void BTree::insert(const Bytes& key, const Bytes& data) {
    if (!present()) corrupt("B-tree is missing");
    Rec r = key;
    r.insert(r.end(), data.begin(), data.end());
    if (r.size() & 1) r.push_back(0);
    if (r.size() + 2 > (nodeSize_ - kDesc - 2) / 2u) fail(Err::Invalid, "B-tree record is too large");
    if (!depth_) {
        Node n{allocNode(), Bytes(nodeSize_)};
        n.buf[8] = u8(kLeaf);
        n.buf[9] = 1;
        std::vector<Rec> one{std::move(r)};
        rebuild(n.buf, one, 0, 1);
        write(n.no, n.buf);
        root_ = firstLeaf_ = lastLeaf_ = n.no;
        depth_ = 1;
    } else {
        insertAt(1, std::move(r));
    }
    leafRecords_++;
    headerDirty_ = true;
}
void BTree::erase(const Bytes& key) {
    if (!present() || !depth_) fail(Err::NotFound, "record not found");
    Node n = descend(key.data(), 1);
    int i = upper(n.buf, key.data());
    if (i < 0 || cmp_(rec(n.buf, i).first, key.data()) != 0) fail(Err::NotFound, "record not found");
    auto recs = records(n.buf);
    Bytes first = recs[0];
    recs.erase(recs.begin() + i);
    store(n, recs, first);
    leafRecords_--;
    headerDirty_ = true;
    collapse();
}
void BTree::replace(const Bytes& key, const Bytes& data) {
    if (!present() || !depth_) fail(Err::NotFound, "record not found");
    Node n = descend(key.data(), 1);
    int i = upper(n.buf, key.data());
    if (i < 0 || cmp_(rec(n.buf, i).first, key.data()) != 0) fail(Err::NotFound, "record not found");
    auto [p, len] = rec(n.buf, i);
    size_t k = recKeyLen(p);
    if (len - k != data.size()) corrupt("record changed size");
    std::memcpy(n.buf.data() + (p - n.buf.data()) + k, data.data(), data.size());
    write(n.no, n.buf);
}

// --- node allocation ---------------------------------------------------------

u32 BTree::allocNode() {
    if (!free_) grow();
    for (int pass = 0; pass < 2; pass++) {
        u32 base = 0;
        for (auto& m : maps_) {
            u32 bits = m.len * 8;
            if (base + bits > hint_ && base < total_) {
                Bytes b(nodeSize_);
                store_.metaRead(fork_, u64(m.node) * nodeSize_, b.data(), nodeSize_);
                for (u32 i = hint_ > base ? hint_ - base : 0; i < bits && base + i < total_; i++) {
                    u8& byte = b[m.off + i / 8];
                    if (byte == 0xFF) { i |= 7; continue; }
                    if (byte & (0x80 >> (i % 8))) continue;
                    byte |= u8(0x80 >> (i % 8));
                    write(m.node, b);
                    free_--;
                    hint_ = base + i + 1;
                    headerDirty_ = true;
                    return base + i;
                }
            }
            base += bits;
        }
        hint_ = 0;
    }
    corrupt("B-tree free node count is wrong");
}
void BTree::freeNode(u32 no) {
    u32 base = 0;
    for (auto& m : maps_) {
        u32 bits = m.len * 8;
        if (no < base + bits) {
            Bytes b(nodeSize_);
            store_.metaRead(fork_, u64(m.node) * nodeSize_, b.data(), nodeSize_);
            u8& byte = b[m.off + (no - base) / 8];
            u8 bit = u8(0x80 >> ((no - base) % 8));
            if (!(byte & bit)) corrupt("B-tree node is already free");
            byte &= u8(~bit);
            write(m.node, b);
            // macOS expects unused nodes to be zero.
            write(no, Bytes(nodeSize_));
            free_++;
            hint_ = std::min(hint_, no);
            headerDirty_ = true;
            return;
        }
        base += bits;
    }
    corrupt("B-tree node is outside the map");
}
void BTree::grow() {
    store_.metaGrow(id_, fork_, std::max<u64>(nodeSize_, std::min<u64>(clump_, 16u << 20)));
    u64 now = fork_.logical / nodeSize_;
    if (now > 0xFFFFFFF0u) fail(Err::NoSpace, "B-tree is full");
    free_ += u32(now) - total_;
    u32 next = total_;
    total_ = u32(now);
    u64 covered = 0;
    for (auto& m : maps_) covered += u64(m.len) * 8;
    std::vector<u32> added;
    while (covered < total_) {
        Bytes b(nodeSize_);
        u32 len = nodeSize_ - u32(kDesc) - 6;
        b[8] = kMap;
        put16(b.data() + 10, 1);
        put16(b.data() + nodeSize_ - 2, u16(kDesc));
        put16(b.data() + nodeSize_ - 4, u16(kDesc + len));
        u32 no = next++;
        write(no, b);
        Bytes prev(nodeSize_);
        u32 last = maps_.back().node;
        store_.metaRead(fork_, u64(last) * nodeSize_, prev.data(), nodeSize_);
        put32(prev.data(), no);
        write(last, prev);
        maps_.push_back({no, u32(kDesc), len});
        added.push_back(no);
        covered += u64(len) * 8;
    }
    for (u32 no : added) {
        u32 base = 0;
        for (auto& m : maps_) {
            if (no < base + m.len * 8) {
                Bytes b(nodeSize_);
                store_.metaRead(fork_, u64(m.node) * nodeSize_, b.data(), nodeSize_);
                b[m.off + (no - base) / 8] |= u8(0x80 >> ((no - base) % 8));
                write(m.node, b);
                free_--;
                break;
            }
            base += m.len * 8;
        }
    }
    headerDirty_ = true;
}
void BTree::flushHeader() {
    if (!headerDirty_) return;
    Bytes b(nodeSize_);
    store_.metaRead(fork_, 0, b.data(), nodeSize_);
    u8* r = b.data() + kDesc;
    put16(r, depth_);
    put32(r + 2, root_);
    put32(r + 6, leafRecords_);
    put32(r + 10, firstLeaf_);
    put32(r + 14, lastLeaf_);
    put32(r + 22, total_);
    put32(r + 26, free_);
    write(0, b);
    headerDirty_ = false;
}

u32 BTree::verify() {
    if (!present() || !depth_) return 0;
    u32 seen = 0;
    std::function<void(u32, int, const u8*)> walk = [&](u32 no, int h, const u8* expect) {
        Node n = read(no, h);
        if (expect && cmp_(rec(n.buf, 0).first, expect)) corrupt("index key does not match child");
        for (int i = 0; i < count(n.buf); i++) {
            if (i && cmp_(rec(n.buf, i - 1).first, rec(n.buf, i).first) >= 0) corrupt("keys out of order in node " + std::to_string(no) + " at record " + std::to_string(i));
            auto [p, len] = rec(n.buf, i);
            if (h > 1) walk(be32(p + len - 4), h - 1, p); else seen++;
        }
    };
    walk(root_, depth_, nullptr);
    if (seen != leafRecords_) corrupt("leaf record count is wrong");
    return seen;
}
}  // namespace hfs
