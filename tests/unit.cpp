// unit <journaled image>: single cases that random testing would rarely hit.
#include <fstream>
#include <iostream>
#include "../src/core/volume.h"
using namespace hfs;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAILED line " << __LINE__ << ": " #c "\n"; return 1; } } while (0)
struct Mem : Device {
    Bytes d;
    u64 size() const override { return d.size(); }
    void read(u64 o, void* b, size_t n) override { std::memcpy(b, d.data() + o, n); }
    void write(u64 o, const void* b, size_t n) override { std::memcpy(d.data() + o, b, n); }
    void flush() override {}
};
// Loses power as soon as a transaction is safely in the journal: none of it reached its place yet.
struct Cut : Device {
    std::shared_ptr<Mem> m;
    int left = -1;   // flushes until the cut; negative means never
    u64 size() const override { return m->size(); }
    void read(u64 o, void* b, size_t n) override { m->read(o, b, n); }
    void write(u64 o, const void* b, size_t n) override { if (left) m->write(o, b, n); }
    void flush() override { if (left > 0) left--; }
};
template <class F> bool fails(Err want, F&& f) { try { f(); } catch (const Error& e) { return e.code == want; } return false; }
static void put(Volume& v, std::u16string_view name, const char* text) {
    auto h = v.open(v.create(kRootId, name, false));
    v.write(h, 0, text, std::strlen(text));
    v.close(h);
}
static std::string get(Volume& v, const NodePtr& h) { char b[100]; return {b, v.read(h, 0, b, 100)}; }

int main(int, char** a) {
    std::ifstream f(a[1], std::ios::binary);
    auto m = std::make_shared<Mem>();
    m->d.assign(std::istreambuf_iterator<char>(f), {});
    auto part = findVolumes(*m).at(0);
    auto dev = std::make_shared<SliceDevice>(m, part.offset, part.size);
    {   // Another computer changes the disk while this one has it mounted.
        Bytes before = m->d;
        Volume v(dev, {});
        put(v, u"mine", "1");
        v.sync();
        m->d = before;
        { Volume other(dev, {}); put(other, u"theirs", "2"); other.unmount(); }
        Bytes theirs = m->d;
        bool refused = fails(Err::Io, [&] { put(v, u"stale", "3"); v.sync(); });
        CHECK(refused);
        CHECK(fails(Err::Io, [&] { put(v, u"again", "4"); }));
        try { v.unmount(); } catch (const Error&) {}
        // Nothing but file data in free space may have been written.
        Volume check(dev, {true});
        check.verifyTrees();
        CHECK(check.lookup(kRootId, u"theirs"));
        CHECK(!check.lookup(kRootId, u"stale"));
    }
    Volume v(dev, {});
    {   // Replacing a file that is still open.
        put(v, u"target", "old");
        put(v, u"new", "fresh");
        auto t = v.open(v.lookup(kRootId, u"target")->info.id);
        auto n = v.open(v.lookup(kRootId, u"NEW")->info.id);
        CHECK(fails(Err::Exists, [&] { v.rename(n, kRootId, u"target", false); }));
        v.rename(n, kRootId, u"target", true);
        v.write(t, 0, "late", 4);   // must go nowhere
        v.close(t);
        CHECK(get(v, n) == "fresh");
        v.close(n);
        CHECK(!v.lookup(kRootId, u"new"));
    }
    {   // Write modes used by Windows' cache manager.
        put(v, u"modes", "12345");
        auto h = v.open(v.lookup(kRootId, u"modes")->info.id);
        CHECK(v.write(h, 3, "abcdef", 6, Volume::Write::WithinSize) == 2);
        CHECK(get(v, h) == "123ab");
        CHECK(v.write(h, 99, "z", 1, Volume::Write::WithinSize) == 0);
        v.write(h, 0, "END", 3, Volume::Write::Append);
        CHECK(get(v, h) == "123abEND");
        v.resize(h, 100);
        CHECK(v.info(h).size == 100);
        v.close(h);
    }
    CHECK(fails(Err::Access, [&] { v.create(kRootId, u".journal", false); }));
    CHECK(!v.lookup(kRootId, u".journal"));
    CHECK(fails(Err::NameTooLong, [&] { v.create(kRootId, std::u16string(256, u'a'), false); }));
    CHECK(fails(Err::Exists, [&] { v.create(kRootId, u"MODES", true); }));
    CHECK(toWindows(u"a/b") == u"a\uf02fb" && toDisk(u"a\uf02fb") == u"a/b");
    CHECK(toWindows(u"dots..") == u"dots\uf02e\uf02e" && toDisk(toWindows(u"dots..")) == u"dots..");
    v.verifyTrees();
    v.unmount();
    CHECK(fails(Err::Io, [&] { v.create(kRootId, u"late", false); }));
    std::ofstream(a[2], std::ios::binary).write(reinterpret_cast<char*>(m->d.data()), std::streamsize(m->d.size()));
    {
        auto cut = std::make_shared<Cut>();
        cut->m = m;
        auto before = m->d;
        {
            Volume w(std::make_shared<SliceDevice>(cut, part.offset, part.size), {});
            put(w, u"first", "1");
            w.sync();
            for (int i = 0; i < 40; i++) put(w, u"cut" + utf16(std::to_string(i)), "x");
            cut->left = 3;   // body, block list, journal header
            try { w.sync(); w.unmount(); } catch (const Error&) {}
        }
        auto image = m->d;
        Volume r(dev, {});
        CHECK(r.replayed());
        for (int i = 0; i < 40; i++) CHECK(r.lookup(kRootId, u"cut" + utf16(std::to_string(i))));
        r.verifyTrees();
        r.unmount();
        // For macOS to recover by itself.
        std::ofstream(a[3], std::ios::binary).write(reinterpret_cast<char*>(image.data()), std::streamsize(image.size()));
    }
    std::cout << "unit tests passed\n";
}
