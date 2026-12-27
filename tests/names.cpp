// names <image> <tsv>: checks decomposition and case-insensitive order against names macOS stored.
#include <fstream>
#include <iostream>
#include "../src/core/volume.h"
using namespace hfs;
int main(int, char** a) {
    Volume v(openImage(a[1], false), {true});
    v.verifyTrees();   // fails if our ordering differs from the order macOS chose
    auto dir = v.lookup(kRootId, u"n");
    std::unordered_map<u32, u32> chars;
    std::ifstream f(a[2]);
    long id, c;
    std::vector<std::pair<u32, u32>> same;
    while (f >> id >> c) if (id > 0) chars[u32(id)] = u32(c); else same.push_back({u32(-id), u32(c)});
    int bad = 0, n = 0;
    for (auto& e : v.list(dir->info.id)) {
        u32 ch = chars.at(e.info.id);
        std::u16string want = u"x";
        if (ch) want += char16_t(ch);
        n++;
        bool remapped = ch >= 0xF001 && ch < 0xF080;  // stands for characters Windows forbids
        if (ch < 0xFFFE && !remapped && toDisk(want) != e.name && bad++ < 10) std::cerr << "decomposition differs for U+" << std::hex << ch << std::dec << "\n";
        auto r = v.lookup(dir->info.id, toWindows(e.name));
        if ((!r || r->info.id != e.info.id) && bad++ < 10) std::cerr << "round trip fails for U+" << std::hex << ch << std::dec << "\n";
    }
    for (auto& [x, y] : same) {
        auto p = v.lookup(dir->info.id, std::u16string(u"x") + char16_t(x));
        if ((!p || chars.at(p->info.id) != y) && bad++ < 10) std::cerr << "collision missed for U+" << std::hex << x << std::dec << "\n";
    }
    std::cout << n << " names and " << same.size() << " collisions checked, " << bad << " problems\n";
    return bad != 0;
}
