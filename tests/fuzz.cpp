// fuzz <image> <seed> <seconds>: damages metadata, or makes writes fail part way, and uses the
// volume anyway. Any outcome is fine except a crash, a hang, or an error that is not reported.
#include <chrono>
#include <fstream>
#include <iostream>
#include <random>
#include "../src/core/volume.h"
using namespace hfs;
using Clock = std::chrono::steady_clock;

struct Overlay : Device {   // copy-on-write view, so each round starts from the same disk
    const Bytes& base;
    std::unordered_map<u64, Bytes> pages;
    i64 writesLeft = -1;
    explicit Overlay(const Bytes& b) : base(b) {}
    u64 size() const override { return base.size(); }
    void io(u64 o, u8* b, size_t n, bool w) {
        if (o > size() || n > size() - o) fail(Err::Io, "range");
        while (n) {
            u64 p = o / 4096; size_t in = size_t(o % 4096), k = std::min(n, 4096 - in);
            auto it = pages.find(p);
            if (w && it == pages.end()) { Bytes c(4096); std::memcpy(c.data(), base.data() + p * 4096, size_t(std::min<u64>(4096, size() - p * 4096))); it = pages.emplace(p, std::move(c)).first; }
            if (w) std::memcpy(it->second.data() + in, b, k);
            else std::memcpy(b, it == pages.end() ? base.data() + o : it->second.data() + in, k);
            o += k; b += k; n -= k;
        }
    }
    void read(u64 o, void* b, size_t n) override { io(o, static_cast<u8*>(b), n, false); }
    void write(u64 o, const void* b, size_t n) override {
        if (writesLeft == 0) fail(Err::Io, "unplugged");
        if (writesLeft > 0) writesLeft--;
        io(o, static_cast<u8*>(const_cast<void*>(b)), n, true);
    }
    void flush() override { if (writesLeft == 0) fail(Err::Io, "unplugged"); }
};

int main(int, char** a) {
    std::ifstream f(a[1], std::ios::binary);
    Bytes img((std::istreambuf_iterator<char>(f)), {});
    std::mt19937_64 rng(std::stoull(a[2]));
    auto stop = Clock::now() + std::chrono::seconds(std::stoi(a[3]));
    auto parts = [&] { Overlay o(img); return findVolumes(o); }();
    if (parts.size() != 1) return 1;
    const u8* vh = img.data() + parts[0].offset + 1024;
    u32 bs = be32(vh + 40);
    std::vector<std::pair<u64, u64>> regions{{1024, 512}, {u64(be32(vh + 12)) * bs, 52}};
    for (size_t at : {112, 192, 272, 352}) if (be32(vh + at + 20)) regions.push_back({u64(be32(vh + at + 16)) * bs, std::min<u64>(be64(vh + at), u64(be32(vh + at + 20)) * bs)});
    { const u8* jib = img.data() + parts[0].offset + u64(be32(vh + 12)) * bs; if (be32(vh + 12)) regions.push_back({be64(jib + 36), 600000}); }
    int rounds = 0, mounted = 0, refused = 0, errors = 0;
    double slowest = 0;
    while (Clock::now() < stop) {
        auto t0 = Clock::now();
        auto o = std::make_shared<Overlay>(img);
        bool unplug = rng() % 4 == 0;
        if (!unplug) for (u64 i = 0, n = 1 + rng() % 12; i < n; i++) {
            auto [off, len] = regions[rng() % regions.size()];
            u64 span = rng() % 2 ? len : std::min<u64>(len, 40000);
            u64 at = parts[0].offset + off + rng() % span;
            u8 v[4];
            u64 r = rng();
            static const u32 nasty[] = {0, 1, 0xFFFFFFFF, 0x7FFFFFFF, 0x80000000, 0xFFFF0000};
            if (rng() % 3) std::memcpy(v, &r, 4); else put32(v, nasty[rng() % 6]);
            o->write(std::min<u64>(at, img.size() - 4), v, 1 + rng() % 4);
        }
        rounds++;
        try {
            Volume v(std::make_shared<SliceDevice>(o, parts[0].offset, parts[0].size), {rng() % 4 == 0});
            mounted++;
            if (unplug) o->writesLeft = i64(rng() % 200);
            std::vector<Entry> all;
            std::vector<u32> todo{kRootId};
            for (size_t i = 0; i < todo.size() && i < 60; i++)
                try { for (auto& e : v.list(todo[i])) { if (e.info.kind == Kind::Folder) todo.push_back(e.info.id); all.push_back(e); } } catch (const Error&) { errors++; }
            Bytes buf(70000, 7);
            for (int k = 0; k < 40 && !all.empty(); k++) try {
                const Entry e = all[rng() % all.size()];
                u32 dir = todo[rng() % todo.size()];
                auto h = v.open(e.info.id);
                struct Close { Volume& v; NodePtr h; ~Close() { try { v.close(h); } catch (const Error&) {} } } c{v, h};
                switch (rng() % 7) {
                    case 0: if (e.info.kind != Kind::Folder) v.read(h, rng() % (e.info.size + 1), buf.data(), buf.size()); break;
                    case 1: v.create(dir, utf16("new" + std::to_string(rng() % 1000)), rng() % 2); break;
                    case 2: v.write(h, rng() % 100000, buf.data(), 1 + rng() % buf.size()); break;
                    case 3: v.remove(h); break;
                    case 4: v.rename(h, dir, utf16("moved" + std::to_string(rng() % 1000)), true); break;
                    case 5: v.resize(h, rng() % 200000); break;
                    case 6: v.sync(); break;
                }
            } catch (const Error&) { errors++; }
            try { v.unmount(); } catch (const Error&) { errors++; }
        } catch (const Error&) { refused++; }
        if (unplug) {   // the disk must still be usable after being plugged back in
            o->writesLeft = -1;
            Volume v(std::make_shared<SliceDevice>(o, parts[0].offset, parts[0].size), {});
            v.verifyTrees();
        }
        slowest = std::max(slowest, std::chrono::duration<double>(Clock::now() - t0).count());
    }
    std::cout << "rounds " << rounds << " mounted " << mounted << " refused " << refused << " errors reported " << errors << " slowest " << slowest << "s\n";
}
