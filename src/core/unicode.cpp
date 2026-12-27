#include "unicode.h"
#include <algorithm>
#include <iterator>

namespace hfs {
namespace {
struct Decomp { u16 c; u16 to[4]; };
struct Compose { u16 a, b, c; };
struct Ccc { u16 c; u8 k; };
struct Upper { u16 c, u; };
#include "unicode_tables.inc"

template <class T, size_t N>
const T* lookup(const T (&t)[N], u16 c) {
    auto it = std::lower_bound(std::begin(t), std::end(t), c, [](const T& x, u16 v) { return x.c < v; });
    return it != std::end(t) && it->c == c ? it : nullptr;
}
u8 cls(char16_t c) {
    if (c < 0x300) return 0;
    auto* e = lookup(kCcc, u16(c));
    return e ? e->k : u8(0);
}
char16_t composePair(char16_t a, char16_t b) {
    if (a >= 0x1100 && a < 0x1113 && b >= 0x1161 && b < 0x1176)
        return char16_t(0xAC00 + ((a - 0x1100) * 21 + (b - 0x1161)) * 28);
    if (a >= 0xAC00 && a <= 0xD7A3 && (a - 0xAC00) % 28 == 0 && b > 0x11A7 && b < 0x11C3)
        return char16_t(a + (b - 0x11A7));
    auto it = std::lower_bound(std::begin(kCompose), std::end(kCompose), std::pair<u16, u16>(a, b),
                               [](const Compose& x, const std::pair<u16, u16>& v) { return std::pair<u16, u16>(x.a, x.b) < v; });
    return it != std::end(kCompose) && it->a == a && it->b == b ? char16_t(it->c) : char16_t(0);
}
bool forbidden(char16_t c) {
    return c < 32 || c == '"' || c == '*' || c == '/' || c == ':' || c == '<' || c == '>' || c == '?' || c == '\\' || c == '|';
}
}  // namespace

std::u16string decompose(std::u16string_view s) {
    std::u16string out;
    out.reserve(s.size() + 8);
    bool marks = false;
    for (char16_t c : s) {
        if (c < 0xC0) { out += c; continue; }
        if (c >= 0xAC00 && c <= 0xD7A3) {
            int i = c - 0xAC00;
            out += char16_t(0x1100 + i / 588);
            out += char16_t(0x1161 + i % 588 / 28);
            if (i % 28) out += char16_t(0x11A7 + i % 28);
            continue;
        }
        if (auto* d = lookup(kDecomp, u16(c))) {
            for (u16 x : d->to) if (x) out += char16_t(x);
            marks = true;
        } else {
            out += c;
            marks |= cls(c) != 0;
        }
    }
    if (marks)
        for (size_t i = 0; i < out.size();) {
            if (!cls(out[i])) { i++; continue; }
            size_t j = i;
            while (j < out.size() && cls(out[j])) j++;
            std::stable_sort(out.begin() + long(i), out.begin() + long(j), [](char16_t a, char16_t b) { return cls(a) < cls(b); });
            i = j;
        }
    return out;
}

std::u16string compose(std::u16string_view s) {
    std::u16string out;
    out.reserve(s.size());
    size_t starter = std::u16string::npos;
    int last = -1;  // class of the last kept character after the starter, -1 if none
    for (char16_t c : s) {
        int k = cls(c);
        if (starter != std::u16string::npos && (last < k || last == -1) && !(last == 0)) {
            if (char16_t p = composePair(out[starter], c)) { out[starter] = p; continue; }
        }
        out += c;
        if (k == 0) { starter = out.size() - 1; last = -1; }
        else last = k;
    }
    return out;
}

u16 upcase(u16 c) {
    if (c < 0x80) return c >= 'a' && c <= 'z' ? u16(c - 32) : c;
    auto* e = lookup(kUpper, c);
    return e ? e->u : c;
}
std::u16string foldCase(std::u16string_view s) {
    std::u16string r(s);
    for (auto& c : r) c = char16_t(upcase(u16(c)));
    return r;
}

namespace {
#include "hfs_fold.inc"
}
u16 hfsFold(u16 c) {
    if (c < 0x80) return c == 0 ? u16(0xFFFF) : c >= 'A' && c <= 'Z' ? u16(c + 32) : c;
    auto* e = lookup(kHfsFold, c);
    return e ? e->u : c;
}
int compareFolded(const u8* a, u32 alen, const u8* b, u32 blen) {
    u32 i = 0, j = 0;
    while (true) {
        u16 x = 0, y = 0;
        while (i < alen && !(x = hfsFold(be16(a + 2 * i++)))) {}
        while (j < blen && !(y = hfsFold(be16(b + 2 * j++)))) {}
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}

std::u16string toWindows(std::u16string_view disk) {
    std::u16string s = compose(disk);
    if (decompose(s) != disk) s = disk;  // not in the usual form: show it exactly as stored
    // macOS shows a stored zero as U+2400 and stores U+2400 as zero.
    for (auto& c : s) if (forbidden(c)) c = c ? char16_t(0xF000 + c) : u'\u2400';
    // Windows strips trailing dots and spaces, which would make such files unreachable.
    for (size_t i = s.size(); i-- > 0 && (s[i] == '.' || s[i] == ' ');) s[i] = char16_t(0xF000 + s[i]);
    return s;
}
std::u16string toDisk(std::u16string_view win) {
    std::u16string s(win);
    for (auto& c : s)
        if (c == 0x2400) c = 0;
        else if (c >= 0xF001 && c < 0xF080 && (forbidden(char16_t(c - 0xF000)) || c == 0xF02E || c == 0xF020)) c = char16_t(c - 0xF000);
    return decompose(s);
}

std::string utf8(std::u16string_view s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        u32 c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000)
            c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00u);
        if (c < 0x80) o += char(c);
        else if (c < 0x800) { o += char(0xC0 | c >> 6); o += char(0x80 | (c & 63)); }
        else if (c < 0x10000) { o += char(0xE0 | c >> 12); o += char(0x80 | (c >> 6 & 63)); o += char(0x80 | (c & 63)); }
        else { o += char(0xF0 | c >> 18); o += char(0x80 | (c >> 12 & 63)); o += char(0x80 | (c >> 6 & 63)); o += char(0x80 | (c & 63)); }
    }
    return o;
}
std::u16string utf16(std::string_view s) {
    std::u16string o;
    for (size_t i = 0; i < s.size();) {
        u8 b = u8(s[i]);
        int n = b < 0x80 ? 0 : b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : -1;
        if (n < 0 || i + size_t(n) >= s.size()) { o += u'\xFFFD'; i++; continue; }
        u32 c = n == 0 ? b : b & (0x3F >> n);
        for (int k = 1; k <= n; k++) c = c << 6 | (u8(s[i + size_t(k)]) & 63);
        i += size_t(n) + 1;
        if (c >= 0x10000) { c -= 0x10000; o += char16_t(0xD800 + (c >> 10)); o += char16_t(0xDC00 + (c & 0x3FF)); }
        else o += char16_t(c);
    }
    return o;
}
}  // namespace hfs
