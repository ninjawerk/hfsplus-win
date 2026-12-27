// Name handling: HFS+ stores decomposed UTF-16, Windows expects composed names.
#pragma once
#include <string>
#include "common.h"

namespace hfs {
std::u16string decompose(std::u16string_view s);
std::u16string compose(std::u16string_view s);
u16 upcase(u16 c);                            // simple Unicode case folding, for Windows lookups
std::u16string foldCase(std::u16string_view s);
int compareFolded(const u8* a, u32 alen, const u8* b, u32 blen);  // case-insensitive HFS+ order, big-endian input
u16 hfsFold(u16 c);                           // 0 means the character is ignored

// Characters that Windows forbids in names are shown as U+F000 + c, as Cygwin and WSL do.
std::u16string toWindows(std::u16string_view disk);
std::u16string toDisk(std::u16string_view win);

std::string utf8(std::u16string_view s);
std::u16string utf16(std::string_view s);
}  // namespace hfs
