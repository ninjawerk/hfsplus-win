// Randomised test: runs operations against a volume held in memory and against a simple model,
// then checks that both agree. With --crash it also rebuilds the disk as it could look after
// power loss at random moments, and checks that everything synced earlier survived.
//
// stress <in.img> <out.img> <seed> <ops> [--manifest file] [--crash count dir] [--mode mixed|names|frag]
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include "../src/core/volume.h"
using namespace hfs;

#define CHECK(c, m) do { if (!(c)) { std::cerr << "FAILED line " << __LINE__ << ": " << m << "\n"; std::exit(1); } } while (0)

struct MemDevice : Device {
    struct Write { u64 off; Bytes data; bool flush; };
    Bytes d;
    std::vector<Write> log;
    bool record = false;
    u64 size() const override { return d.size(); }
    void read(u64 o, void* b, size_t n) override { CHECK(o + n <= d.size(), "read range"); std::memcpy(b, d.data() + o, n); }
    void write(u64 o, const void* b, size_t n) override {
        CHECK(o + n <= d.size(), "write range");
        std::memcpy(d.data() + o, b, n);
        if (record) log.push_back({o, Bytes(static_cast<const u8*>(b), static_cast<const u8*>(b) + n), false});
    }
    void flush() override { if (record) log.push_back({0, {}, true}); }
};
// The volume inside an image, whether or not the image has a partition table.
static DevicePtr volumeOf(const std::shared_ptr<MemDevice>& d) {
    auto v = findVolumes(*d);
    CHECK(v.size() == 1, "expected one volume, found " << v.size());
    return std::make_shared<SliceDevice>(d, v[0].offset, v[0].size);
}
static Bytes load(const std::string& p) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    CHECK(f, "open " << p);
    Bytes b(size_t(f.tellg()));
    f.seekg(0);
    f.read(reinterpret_cast<char*>(b.data()), std::streamsize(b.size()));
    return b;
}
static void save(const std::string& p, const Bytes& b) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
    CHECK(f, "write " << p);
}
static u64 hashOf(const Bytes& b) { u64 h = 1469598103934665603ull; for (u8 c : b) h = (h ^ c) * 1099511628211ull; return h; }

struct Item { bool dir; Bytes data; int uid; };
using Tree = std::map<std::u16string, Item>;   // full path, separated by '/', Windows-style names

struct Runner {
    std::mt19937_64 rng;
    Tree model;
    std::shared_ptr<MemDevice> dev;
    std::unique_ptr<Volume> vol;
    int nextUid = 1;
    std::string mode;
    // For crash checks: what was durable at each point of the write log.
    struct Mark { size_t logPos; Tree tree; };
    std::vector<Mark> marks;
    struct Touch { size_t logPos; int uid; std::u16string path; bool content; };
    std::vector<Touch> touches;

    u64 pick(u64 n) { return rng() % n; }
    void touch(int uid, const std::u16string& p, bool content) { touches.push_back({dev->log.size(), uid, p, content}); }

    std::u16string name() {
        static const std::u16string special[] = {u"\u00e9t\u00e9", u"\ud55c\uae00", u"\u1e69", u"a\u0323\u0307", u"\U0001F600", u"\u03a3\u03c3", u"tail\uf02e", u"q\uf03f", u"\u212b", u"\uf900"};
        std::u16string s = pick(5) ? u"f" : special[pick(10)];
        size_t n = mode == "names" ? 1 + pick(180) : 1 + pick(14);
        for (size_t i = 0; i < n; i++) s += u"abcdefghijklmnopqrstuvwxyzABCDEFGHIJ0123456789 _-"[pick(48)];
        if (s.back() == ' ') s += u'x';
        return s;
    }
    std::u16string randomDir() {
        std::vector<const std::u16string*> d;
        for (auto& [p, i] : model) if (i.dir) d.push_back(&p);
        return d.empty() || pick(4) == 0 ? u"" : *d[pick(d.size())];
    }
    const std::u16string* randomItem(int want) {  // 0 file, 1 folder, 2 any
        if (model.empty()) return nullptr;
        for (int t = 0; t < 30; t++) {
            auto it = std::next(model.begin(), long(pick(model.size())));
            if (want == 2 || it->second.dir == (want == 1)) return &it->first;
        }
        return nullptr;
    }
    u32 resolve(const std::u16string& path) {
        u32 id = kRootId;
        for (size_t a = 0; a < path.size();) {
            size_t b = path.find(u'/', a);
            if (b == std::u16string::npos) b = path.size();
            auto e = vol->lookup(id, path.substr(a, b - a));
            CHECK(e, "lost " << utf8(path));
            id = e->info.id;
            a = b + 1;
        }
        return id;
    }
    static std::pair<std::u16string, std::u16string> split(const std::u16string& p) {
        size_t s = p.rfind(u'/');
        return s == std::u16string::npos ? std::pair{std::u16string(), p} : std::pair{p.substr(0, s), p.substr(s + 1)};
    }
    static std::u16string join(const std::u16string& d, const std::u16string& n) { return d.empty() ? n : d + u"/" + n; }
    bool taken(const std::u16string& dir, const std::u16string& n) {
        // Windows treats names that differ only in case, or only in composition, as equal.
        auto want = foldCase(toWindows(toDisk(n)));
        for (auto& [p, i] : model) { auto [d, x] = split(p); if (d == dir && foldCase(toWindows(toDisk(x))) == want) return true; }
        return false;
    }
    Bytes random(size_t n) { Bytes b(n); u64 s = rng(); for (auto& c : b) { s = s * 6364136223846793005ull + 1442695040888963407ull; c = u8(s >> 56); } return b; }

    void step() {
        u64 k = pick(100);
        if (k < 30 || model.size() < 5) {                      // create a file and write it in pieces
            auto dir = randomDir(); auto n = name();
            if (taken(dir, n)) return;
            auto path = join(dir, n);
            int uid = nextUid++;
            touch(uid, path, true);
            u32 id = vol->create(resolve(dir), n, false);
            auto h = vol->open(id);
            Bytes data = random(pick(8) ? pick(20000) : pick(400000));
            if (pick(2)) vol->resize(h, data.size());          // Explorer sets the final size first
            for (size_t o = 0; o < data.size();) {
                size_t c = std::min<size_t>(data.size() - o, 1 + pick(70000));
                CHECK(vol->write(h, o, data.data() + o, c) == c, "short write");
                o += c;
            }
            vol->close(h);
            model[path] = {false, data, uid};
        } else if (k < 40) {
            auto dir = randomDir(); auto n = name();
            if (taken(dir, n) || std::count(dir.begin(), dir.end(), u'/') > 5) return;
            auto path = join(dir, n);
            int uid = nextUid++;
            touch(uid, path, true);
            vol->create(resolve(dir), n, true);
            model[path] = {true, {}, uid};
        } else if (k < 60) {                                   // overwrite, extend, leave gaps, truncate
            auto* p = randomItem(0);
            if (!p) return;
            auto& it = model[*p];
            touch(it.uid, *p, true);
            auto h = vol->open(resolve(*p));
            for (u64 i = 0, n = 1 + pick(4); i < n; i++) {
                if (pick(4) == 0) {
                    size_t z = size_t(pick(it.data.size() + 60000));
                    vol->resize(h, z);
                    it.data.resize(z);
                } else {
                    size_t off = size_t(pick(it.data.size() + 30000)), len = 1 + pick(40000);
                    Bytes d = random(len);
                    vol->write(h, off, d.data(), len);
                    if (it.data.size() < off + len) it.data.resize(off + len);
                    std::copy(d.begin(), d.end(), it.data.begin() + long(off));
                }
                if (pick(3) == 0) compare(h, it.data);
            }
            vol->close(h);
        } else if (k < 75) {                                   // delete
            auto* p = randomItem(2);
            if (!p) return;
            auto path = *p;
            bool full = false;
            for (auto& [q, i] : model) full |= q.size() > path.size() && q.compare(0, path.size() + 1, path + u"/") == 0;
            auto h = vol->open(resolve(path));
            if (full) {
                try { vol->remove(h); CHECK(false, "deleted a folder that is not empty"); } catch (const Error& e) { CHECK(e.code == Err::NotEmpty, e.what()); }
            } else {
                touch(model[path].uid, path, true);
                vol->remove(h);
                model.erase(path);
            }
            vol->close(h);
        } else if (k < 95) {                                   // rename or move, sometimes over another file
            auto* p = randomItem(2);
            if (!p) return;
            auto from = *p;
            auto dir = randomDir();
            auto n = pick(6) ? name() : foldCase(split(from).second);
            std::u16string to = join(dir, n);
            bool inside = dir == from || dir.compare(0, from.size() + 1, from + u"/") == 0;
            const std::u16string* over = pick(4) == 0 ? randomItem(0) : nullptr;
            if (over && *over != from && !model[from].dir) to = *over, dir = split(to).first, n = split(to).second, inside = false;
            else over = nullptr;
            if (!over && taken(dir, n)) return;
            auto h = vol->open(resolve(from));
            u32 parent = resolve(dir);
            if (inside) {
                try { vol->rename(h, parent, n, true); CHECK(false, "moved a folder into itself"); } catch (const Error& e) { CHECK(e.code == Err::Invalid, e.what()); }
                vol->close(h);
                return;
            }
            if (over) { touch(model[to].uid, to, true); model.erase(to); }
            Tree moved;
            for (auto it = model.begin(); it != model.end();) {
                if (it->first == from || it->first.compare(0, from.size() + 1, from + u"/") == 0) {
                    auto np = to + it->first.substr(from.size());
                    touch(it->second.uid, np, false);
                    moved[np] = std::move(it->second);
                    it = model.erase(it);
                } else ++it;
            }
            vol->rename(h, parent, n, true);
            vol->close(h);
            model.merge(moved);
        } else if (k < 97) {
            sync();
        } else {
            auto* p = randomItem(2);
            if (!p) return;
            auto h = vol->open(resolve(*p));
            Volume::Change c;
            c.hidden = pick(2); c.readOnly = pick(2);
            vol->setInfo(h, c);
            Info i = vol->info(h);
            CHECK(i.hidden == *c.hidden && (i.kind == Kind::Folder || i.readOnly == *c.readOnly), "attributes");
            c.readOnly = false;
            vol->setInfo(h, c);
            vol->close(h);
        }
    }
    void sync() {
        vol->sync();
        if (dev->record) marks.push_back({dev->log.size(), model});
    }
    void compare(const NodePtr& h, const Bytes& want) {
        Bytes got(want.size() + 10);
        size_t n = 0;
        while (size_t c = vol->read(h, n, got.data() + n, std::min<size_t>(100000, got.size() - n))) n += c;
        got.resize(n);
        CHECK(got == want, "contents differ, " << n << " vs " << want.size());
    }
    static void walk(Volume& v, u32 id, const std::u16string& at, std::map<std::u16string, Info>& out) {
        for (auto& e : v.list(id)) {
            auto p = join(at, toWindows(e.name));
            out[p] = e.info;
            if (e.info.kind == Kind::Folder) walk(v, e.info.id, p, out);
        }
    }
    void import(u32 id, const std::u16string& at) {
        for (auto& e : vol->list(id)) {
            auto p = join(at, toWindows(e.name));
            Item i{e.info.kind == Kind::Folder, Bytes(size_t(e.info.kind == Kind::Folder ? 0 : e.info.size)), nextUid++};
            auto h = vol->open(e.info.id);
            if (!i.dir) CHECK(vol->read(h, 0, i.data.data(), i.data.size()) == i.data.size(), "import");
            vol->close(h);
            bool dir = i.dir;
            model[p] = std::move(i);
            if (dir) import(e.info.id, p);
        }
    }
    void verify() {
        std::map<std::u16string, Info> got;
        walk(*vol, kRootId, u"", got);
        CHECK(got.size() == model.size(), "item count " << got.size() << " vs " << model.size());
        for (auto& [p, i] : model) {
            // The model may hold a decomposed spelling; compare what Windows would see.
            u32 id = resolve(p);
            auto h = vol->open(id);
            if (!i.dir) compare(h, i.data);
            vol->close(h);
        }
        vol->verifyTrees();
    }
    void fragment() {
        for (int i = 0; i < 3000; i++) {
            auto n = u"small" + utf16(std::to_string(i));
            auto h = vol->open(vol->create(kRootId, n, false));
            Bytes d = random(3000);
            vol->write(h, 0, d.data(), d.size());
            vol->close(h);
            model[n] = {false, d, nextUid++};
        }
        for (int i = 0; i < 3000; i += 2) {
            auto n = u"small" + utf16(std::to_string(i));
            auto h = vol->open(resolve(n));
            vol->remove(h);
            vol->close(h);
            model.erase(n);
        }
        // Fill the large free areas, so the next file has to use the holes.
        auto f = vol->open(vol->create(kRootId, u"filler", false));
        u64 leave = 900ull * 4096;
        vol->sync();
        Bytes d = random(size_t(vol->stats().free - leave));
        for (size_t o = 0; o < d.size(); o += 1 << 20) vol->write(f, o, d.data() + o, std::min<size_t>(1 << 20, d.size() - o));
        vol->close(f);
        model[u"filler"] = {false, d, nextUid++};
        for (int k = 0; k < 2; k++) {
            auto n = u"pieces" + utf16(std::to_string(k));
            auto h = vol->open(vol->create(kRootId, n, false));
            Bytes e = random(1500000);
            for (size_t o = 0; o < e.size(); o += 50000) vol->write(h, o, e.data() + o, std::min<size_t>(50000, e.size() - o));
            vol->close(h);
            model[n] = {false, e, nextUid++};
        }
        // Running out of space must fail cleanly and change nothing.
        auto h = vol->open(vol->create(kRootId, u"toobig", false));
        try { vol->resize(h, vol->stats().free + (8u << 20)); CHECK(false, "no disk-full error"); } catch (const Error& e) { CHECK(e.code == Err::NoSpace, e.what()); }
        vol->close(h);
        model[u"toobig"] = {false, {}, nextUid++};
        verify();
        auto g = vol->open(resolve(u"pieces0"));
        vol->resize(g, 700001);
        model[u"pieces0"].data.resize(700001);
        vol->close(g);
        g = vol->open(resolve(u"filler"));
        vol->remove(g);
        vol->close(g);
        model.erase(u"filler");
    }
};

int main(int argc, char** argv) {
    CHECK(argc >= 5, "usage: stress in out seed ops [...]");
    Runner r;
    u64 seed = std::stoull(argv[3]);
    int ops = std::stoi(argv[4]), crashes = 0;
    std::string manifest, dir;
    r.mode = "mixed";
    for (int i = 5; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--manifest") manifest = argv[++i];
        else if (a == "--crash") { crashes = std::stoi(argv[++i]); dir = argv[++i]; }
        else if (a == "--mode") r.mode = argv[++i];
    }
    r.rng.seed(seed);
    r.dev = std::make_shared<MemDevice>();
    r.dev->d = load(argv[1]);
    Bytes base = r.dev->d;
    r.dev->record = crashes > 0;
    try {
        r.vol = std::make_unique<Volume>(volumeOf(r.dev), Volume::Options{});
        CHECK(!r.vol->readOnly(), r.vol->readOnlyReason());
        CHECK(r.dev->log.empty() && r.dev->d == base, "mounting alone must not write");
        r.import(kRootId, u"");   // macOS leaves a few hidden files behind
        r.marks.push_back({0, r.model});
        if (r.mode == "frag") r.fragment();
        for (int i = 0; i < ops; i++) {
            r.step();
            if (i % 250 == 249) r.verify();
        }
        r.verify();
        if (crashes) r.sync();
        r.vol->unmount();
        r.vol = std::make_unique<Volume>(volumeOf(r.dev), Volume::Options{true});
        CHECK(!r.vol->replayed(), "journal must be empty after a clean unmount");
        r.verify();
        r.vol.reset();
    } catch (const Error& e) { CHECK(false, "unexpected error: " << e.what()); }
    save(argv[2], r.dev->d);
    if (!manifest.empty()) {
        std::ofstream f(manifest);
        for (auto& [p, i] : r.model) {
            std::string path;
            for (size_t a = 0; a <= p.size();) { size_t b = std::min(p.find(u'/', a), p.size()); if (a) path += '/'; path += utf8(toDisk(p.substr(a, b - a))); a = b + 1; }
            f << (i.dir ? "d" : "f") << '\t' << i.data.size() << '\t' << hashOf(i.data) << '\t' << path << '\n';
        }
    }
    // --- crash simulation
    auto& log = r.dev->log;
    int replays = 0;
    for (int c = 0; c < crashes; c++) {
        size_t point = 1 + r.pick(log.size());
        size_t lastFlush = 0;
        for (size_t i = 0; i < point; i++) if (log[i].flush) lastFlush = i;
        auto disk = std::make_shared<MemDevice>();
        disk->d = base;
        for (size_t i = 0; i < point; i++) {
            auto& w = log[i];
            if (w.flush) continue;
            if (i < lastFlush) { std::memcpy(disk->d.data() + w.off, w.data.data(), w.data.size()); continue; }
            // Not flushed yet: the drive may have kept any of its sectors.
            u64 fate = r.pick(3);
            for (size_t s = 0; s < w.data.size(); s += 512) {
                if (fate == 0 || (fate == 1 && r.pick(2))) continue;
                std::memcpy(disk->d.data() + w.off + s, w.data.data() + s, std::min<size_t>(512, w.data.size() - s));
            }
        }
        if (!dir.empty()) save(dir + "/raw" + std::to_string(c) + ".img", disk->d);
        const Runner::Mark* m = &r.marks[0];
        for (auto& x : r.marks) if (x.logPos <= point) m = &x;
        try {
            {   // A read-only mount must see the same thing without writing.
                Bytes before = disk->d;
                Volume ro(volumeOf(disk), {true});
                ro.verifyTrees();
                CHECK(disk->d == before, "read-only mount wrote to the disk");
            }
            Volume v(volumeOf(disk), {});
            CHECK(!v.readOnly(), "crash image refused: " << v.readOnlyReason());
            replays += v.replayed();
            v.verifyTrees();
            std::map<std::u16string, Info> got;
            Runner::walk(v, kRootId, u"", got);
            std::map<int, std::set<std::u16string>> paths;
            std::set<int> changed;
            for (auto& t : r.touches) if (t.logPos >= m->logPos && t.logPos <= point) { paths[t.uid].insert(t.path); if (t.content) changed.insert(t.uid); }
            for (auto& [p, i] : m->tree) {
                if (changed.count(i.uid)) continue;
                auto cand = paths[i.uid];
                cand.insert(p);
                int found = 0;
                for (auto& q : cand) {
                    auto it = got.find([&] { std::u16string o; for (size_t a = 0; a <= q.size();) { size_t b = std::min(q.find(u'/', a), q.size()); if (a) o += u'/'; o += toWindows(toDisk(q.substr(a, b - a))); a = b + 1; } return o; }());
                    if (it == got.end() || (it->second.kind == Kind::Folder) != i.dir) continue;
                    if (!i.dir) {
                        if (it->second.size != i.data.size()) continue;
                        auto h = v.open(it->second.id);
                        Bytes b(i.data.size());
                        v.read(h, 0, b.data(), b.size());
                        v.close(h);
                        if (b != i.data) continue;
                    }
                    found++;
                }
                CHECK(found == 1, "crash " << c << " at write " << point << ": synced item " << utf8(p) << " found " << found << " times");
            }
            v.unmount();
        } catch (const Error& e) { CHECK(false, "crash " << c << " at write " << point << ": " << e.what()); }
        if (!dir.empty()) save(dir + "/fixed" + std::to_string(c) + ".img", disk->d);
    }
    std::cout << "ok seed " << seed << " mode " << r.mode << " items " << r.model.size();
    if (crashes) std::cout << " crashes " << crashes << " replayed " << replays << " writes " << log.size() << " syncs " << r.marks.size();
    std::cout << "\n";
}
