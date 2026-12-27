// Command-line access to HFS+ images, for testing and rescue work. See usage().
#include <fstream>
#include <iostream>
#include <iterator>
#include "../core/volume.h"
using namespace hfs;

static int usage() {
    std::cerr << "usage: hfstool <image> <command>\n"
                 "  info               volume details\n"
                 "  ls <path>          list a folder\n"
                 "  tree               list everything\n"
                 "  cat <path>         write a file to standard output\n"
                 "  link <path>        show where a symbolic link points\n"
                 "  put <local> <path> copy a file in\n"
                 "  mkdir|rm <path>    create or delete\n"
                 "  mv <from> <to>     rename or move\n"
                 "  verify             check the B-trees\n"
                 "Only put, mkdir, rm and mv can change the image.\n";
    return 2;
}
static std::pair<std::string, std::string> split(std::string p) {
    while (!p.empty() && p.back() == '/') p.pop_back();
    size_t s = p.rfind('/');
    return s == std::string::npos ? std::pair{std::string(), p} : std::pair{p.substr(0, s), p.substr(s + 1)};
}
static Entry find(Volume& v, const std::string& path) {
    Entry e;
    e.info.id = kRootId;
    e.info.kind = Kind::Folder;
    for (size_t a = 0; a < path.size();) {
        size_t b = std::min(path.find('/', a), path.size());
        if (b > a) {
            auto n = v.lookup(e.info.id, utf16(path.substr(a, b - a)));
            if (!n) fail(Err::NotFound, "no such item: " + path);
            e = *n;
        }
        a = b + 1;
    }
    return e;
}
static void print(const Entry& e, const std::string& prefix) {
    const Info& i = e.info;
    std::cout << (i.kind == Kind::Folder ? 'd' : i.kind == Kind::Symlink ? 'l' : 'f') << (i.readOnly ? 'r' : '-') << (i.hidden ? 'h' : '-')
              << (i.hardLink ? 'H' : '-') << (i.compressed ? 'z' : '-') << ' ' << i.size << '\t' << prefix << utf8(e.shown) << '\n';
}
static void tree(Volume& v, u32 id, const std::string& at, int depth) {
    if (depth > 512) corrupt("folders are nested in a loop");
    for (auto& e : v.list(id)) {
        print(e, at);
        if (e.info.kind == Kind::Folder) tree(v, e.info.id, at + utf8(e.shown) + "/", depth + 1);
    }
}

int main(int argc, char** argv) try {
    if (argc < 3) return usage();
    std::string cmd = argv[2], a = argc > 3 ? argv[3] : "", b = argc > 4 ? argv[4] : "";
    bool write = cmd == "put" || cmd == "mkdir" || cmd == "rm" || cmd == "mv";
    auto disk = openImage(argv[1], write);
    auto parts = findVolumes(*disk);
    if (parts.empty()) fail(Err::NotFound, "no HFS+ volume found");
    Volume v(std::make_shared<SliceDevice>(disk, parts[0].offset, parts[0].size), {!write});
    if (write && v.readOnly()) fail(Err::ReadOnly, v.readOnlyReason());
    if (cmd == "info") {
        auto s = v.stats();
        std::cout << "name\t" << utf8(v.label()) << "\nlayout\t" << parts[0].scheme << "\ncase-sensitive\t" << v.caseSensitive() << "\njournaled\t"
                  << v.journaled() << "\nneeds-replay\t" << v.replayed() << "\ntotal\t" << s.total << "\nfree\t" << s.free << "\nfiles\t" << s.files
                  << "\nfolders\t" << s.folders << "\nblock\t" << s.blockSize << '\n';
    } else if (cmd == "ls") {
        for (auto& e : v.list(find(v, a).info.id)) print(e, "");
    } else if (cmd == "tree") {
        tree(v, kRootId, "", 0);
    } else if (cmd == "cat") {
        auto h = v.open(find(v, a).info.id);
        Bytes buf(1 << 20);
        for (u64 o = 0; size_t n = v.read(h, o, buf.data(), buf.size()); o += n) std::cout.write(reinterpret_cast<char*>(buf.data()), std::streamsize(n));
        v.close(h);
    } else if (cmd == "link") {
        std::cout << v.readLink(find(v, a).info.id) << '\n';
    } else if (cmd == "verify") {
        v.verifyTrees();
        std::cout << "ok\n";
    } else if (cmd == "put") {
        std::ifstream f(a, std::ios::binary);
        if (!f) fail(Err::NotFound, "cannot read " + a);
        auto [d, n] = split(b);
        auto h = v.open(v.create(find(v, d).info.id, utf16(n), false));
        Bytes buf(1 << 20);
        for (u64 o = 0; f.read(reinterpret_cast<char*>(buf.data()), std::streamsize(buf.size())) || f.gcount(); o += u64(f.gcount())) v.write(h, o, buf.data(), size_t(f.gcount()));
        v.close(h);
    } else if (cmd == "mkdir") {
        auto [d, n] = split(a);
        v.create(find(v, d).info.id, utf16(n), true);
    } else if (cmd == "rm") {
        auto h = v.open(find(v, a).info.id);
        v.remove(h);
        v.close(h);
    } else if (cmd == "mv") {
        auto [d, n] = split(b);
        auto h = v.open(find(v, a).info.id);
        v.rename(h, find(v, d).info.id, utf16(n), false);
        v.close(h);
    } else {
        return usage();
    }
    v.unmount();
    return 0;
} catch (const std::exception& e) {
    std::cerr << "hfstool: " << e.what() << '\n';
    return 1;
}
