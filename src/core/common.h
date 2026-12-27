// Shared types, big-endian helpers and errors.
#pragma once
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace hfs {
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i64 = int64_t;

inline u16 be16(const u8* p) { return u16(p[0] << 8 | p[1]); }
inline u32 be32(const u8* p) { return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]; }
inline u64 be64(const u8* p) { return u64(be32(p)) << 32 | be32(p + 4); }
inline u16 le16(const u8* p) { return u16(p[1] << 8 | p[0]); }
inline u32 le32(const u8* p) { return u32(p[3]) << 24 | u32(p[2]) << 16 | u32(p[1]) << 8 | p[0]; }
inline u64 le64(const u8* p) { return u64(le32(p + 4)) << 32 | le32(p); }
inline void put16(u8* p, u16 v) { p[0] = u8(v >> 8); p[1] = u8(v); }
inline void put32(u8* p, u32 v) { put16(p, u16(v >> 16)); put16(p + 2, u16(v)); }
inline void put64(u8* p, u64 v) { put32(p, u32(v >> 32)); put32(p + 4, u32(v)); }

enum class Err {
    NotFound, Exists, NoSpace, Io, Corrupt, NotEmpty, IsDir, NotDir,
    ReadOnly, Unsupported, Invalid, NameTooLong, Access
};

struct Error : std::runtime_error {
    Err code;
    Error(Err c, const std::string& m) : std::runtime_error(m), code(c) {}
};
[[noreturn]] inline void fail(Err c, const std::string& m) { throw Error(c, m); }
[[noreturn]] inline void corrupt(const std::string& m) { throw Error(Err::Corrupt, m); }

using Bytes = std::vector<u8>;
}  // namespace hfs
