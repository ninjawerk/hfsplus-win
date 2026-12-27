#include "device.h"
#include <algorithm>
#include <cstdlib>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace hfs {
namespace {
#ifdef _WIN32
class ImageDevice : public Device {
public:
    ImageDevice(const std::string& path, bool writable) {
        int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        std::wstring w(size_t(n > 0 ? n : 1), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), n);
        h_ = CreateFileW(w.c_str(), GENERIC_READ | (writable ? GENERIC_WRITE : 0), FILE_SHARE_READ,
                         nullptr, OPEN_EXISTING, 0, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) fail(Err::Io, "cannot open " + path);
        LARGE_INTEGER s;
        if (!GetFileSizeEx(h_, &s)) { CloseHandle(h_); fail(Err::Io, "cannot size " + path); }
        size_ = u64(s.QuadPart);
    }
    ~ImageDevice() override { CloseHandle(h_); }
    u64 size() const override { return size_; }
    void read(u64 off, void* buf, size_t len) override { io(off, buf, len, false); }
    void write(u64 off, const void* buf, size_t len) override { io(off, const_cast<void*>(buf), len, true); }
    void flush() override { if (!FlushFileBuffers(h_)) fail(Err::Io, "flush failed"); }
private:
    void io(u64 off, void* buf, size_t len, bool wr) {
        if (off > size_ || len > size_ - off) fail(Err::Io, "access beyond end of image");
        u8* p = static_cast<u8*>(buf);
        while (len) {
            DWORD n = DWORD(std::min<size_t>(len, 1 << 20)), got = 0;
            OVERLAPPED ov{};
            ov.Offset = DWORD(off);
            ov.OffsetHigh = DWORD(off >> 32);
            BOOL ok = wr ? WriteFile(h_, p, n, &got, &ov) : ReadFile(h_, p, n, &got, &ov);
            if (!ok || got == 0) fail(Err::Io, wr ? "write failed" : "read failed");
            p += got; off += got; len -= got;
        }
    }
    HANDLE h_;
    u64 size_ = 0;
};
#else
class ImageDevice : public Device {
public:
    ImageDevice(const std::string& path, bool writable) {
        fd_ = ::open(path.c_str(), writable ? O_RDWR : O_RDONLY);
        if (fd_ < 0) fail(Err::Io, "cannot open " + path + ": " + std::strerror(errno));
        struct stat st;
        if (fstat(fd_, &st) || !S_ISREG(st.st_mode)) { ::close(fd_); fail(Err::Io, path + " is not a regular file"); }
        size_ = u64(st.st_size);
    }
    ~ImageDevice() override { ::close(fd_); }
    u64 size() const override { return size_; }
    void read(u64 off, void* buf, size_t len) override {
        if (off > size_ || len > size_ - off) fail(Err::Io, "read beyond end of image");
        u8* p = static_cast<u8*>(buf);
        while (len) {
            ssize_t n = pread(fd_, p, len, off_t(off));
            if (n <= 0) { if (n < 0 && errno == EINTR) continue; fail(Err::Io, "read failed"); }
            p += n; off += u64(n); len -= size_t(n);
        }
    }
    void write(u64 off, const void* buf, size_t len) override {
        if (off > size_ || len > size_ - off) fail(Err::Io, "write beyond end of image");
        const u8* p = static_cast<const u8*>(buf);
        while (len) {
            ssize_t n = pwrite(fd_, p, len, off_t(off));
            if (n <= 0) { if (n < 0 && errno == EINTR) continue; fail(Err::Io, "write failed"); }
            p += n; off += u64(n); len -= size_t(n);
        }
    }
    void flush() override { if (fsync(fd_)) fail(Err::Io, "flush failed"); }
private:
    int fd_;
    u64 size_ = 0;
};
#endif

struct AlignedBuf {
    explicit AlignedBuf(size_t n) {
#ifdef _WIN32
        p = static_cast<u8*>(_aligned_malloc(n, 4096));
#else
        void* q = nullptr;
        p = posix_memalign(&q, 4096, n) ? nullptr : static_cast<u8*>(q);
#endif
        if (!p) throw std::bad_alloc();
    }
    ~AlignedBuf() {
#ifdef _WIN32
        _aligned_free(p);
#else
        std::free(p);
#endif
    }
    AlignedBuf(const AlignedBuf&) = delete;
    AlignedBuf& operator=(const AlignedBuf&) = delete;
    u8* p;
};
constexpr size_t kChunk = 1 << 20;
}  // namespace

DevicePtr openImage(const std::string& path, bool writable) { return std::make_shared<ImageDevice>(path, writable); }

SliceDevice::SliceDevice(DevicePtr base, u64 off, u64 len) : base_(std::move(base)), off_(off), len_(len) {
    if (off > base_->size() || len > base_->size() - off) corrupt("partition extends past the end of the disk");
}
void SliceDevice::check(u64 off, size_t len) const {
    if (off > len_ || len > len_ - off) fail(Err::Io, "access outside the volume");
}
void SliceDevice::read(u64 off, void* buf, size_t len) { check(off, len); base_->read(off_ + off, buf, len); }
void SliceDevice::write(u64 off, const void* buf, size_t len) { check(off, len); base_->write(off_ + off, buf, len); }

void AlignedDevice::read(u64 off, void* buf, size_t len) {
    if (off > size() || len > size() - off) fail(Err::Io, "read beyond end of disk");
    u8* out = static_cast<u8*>(buf);
    AlignedBuf tmp(std::min<size_t>(kChunk, len + 2 * size_t(sector_)) + sector_);
    while (len) {
        u64 a = off / sector_ * sector_;
        size_t skip = size_t(off - a);
        size_t n = std::min(len, kChunk - skip);
        size_t span = (skip + n + sector_ - 1) / sector_ * sector_;
        base_->read(a, tmp.p, span);
        std::memcpy(out, tmp.p + skip, n);
        out += n; off += n; len -= n;
    }
}
void AlignedDevice::write(u64 off, const void* buf, size_t len) {
    if (off > size() || len > size() - off) fail(Err::Io, "write beyond end of disk");
    const u8* in = static_cast<const u8*>(buf);
    AlignedBuf tmp(std::min<size_t>(kChunk, len + 2 * size_t(sector_)) + sector_);
    while (len) {
        u64 a = off / sector_ * sector_;
        size_t skip = size_t(off - a);
        size_t n = std::min(len, kChunk - skip);
        size_t span = (skip + n + sector_ - 1) / sector_ * sector_;
        if (skip) base_->read(a, tmp.p, sector_);
        if ((skip + n) % sector_ && (span > sector_ || !skip)) base_->read(a + span - sector_, tmp.p + span - sector_, sector_);
        std::memcpy(tmp.p + skip, in, n);
        base_->write(a, tmp.p, span);
        in += n; off += n; len -= n;
    }
}

std::vector<Partition> findVolumes(Device& dev, u32 sector) {
    std::vector<Partition> out;
    auto probe = [&](u64 off, u64 len, const char* scheme) {
        if (off > dev.size() || len > dev.size() - off || len < 8192) return false;
        u8 h[512];
        dev.read(off + 1024, h, 512);
        u16 sig = be16(h), ver = be16(h + 2);
        if (!((sig == 0x482B && ver == 4) || (sig == 0x4858 && ver == 5))) return false;
        for (auto& p : out) if (p.offset == off) return true;
        out.push_back({off, len, scheme, sig == 0x4858});
        return true;
    };
    if (dev.size() < 8192 || probe(0, dev.size(), "whole disk")) return out;
    u8 mbr[512];
    dev.read(0, mbr, 512);
    if (be16(mbr + 510) != 0x55AA) return out;
    bool gpt = false;
    for (int i = 0; i < 4; i++) {
        const u8* e = mbr + 446 + 16 * i;
        if (e[4] == 0xEE) gpt = true;
        else if (e[4]) probe(u64(le32(e + 8)) * sector, u64(le32(e + 12)) * sector, "MBR");
    }
    if (!gpt) return out;
    Bytes h(sector);
    dev.read(sector, h.data(), sector);
    if (std::memcmp(h.data(), "EFI PART", 8)) return out;
    u64 table = le64(h.data() + 72);
    u32 count = le32(h.data() + 80), esz = le32(h.data() + 84);
    if (esz < 128 || esz > 4096 || count > 1024 || table > dev.size() / sector) return out;
    Bytes e(esz);
    for (u32 i = 0; i < count; i++) {
        u64 at = table * sector + u64(i) * esz;
        if (at + esz > dev.size()) break;
        dev.read(at, e.data(), esz);
        u64 first = le64(e.data() + 32), last = le64(e.data() + 40);
        if (!first || last < first || last > dev.size() / sector) continue;
        probe(first * sector, (last - first + 1) * sector, "GPT");
    }
    return out;
}
}  // namespace hfs
