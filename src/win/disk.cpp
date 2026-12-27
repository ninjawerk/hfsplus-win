#include "disk.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>

namespace hfs {
namespace {
std::string lastError(const char* what) {
    return std::string(what) + " (Windows error " + std::to_string(GetLastError()) + ")";
}
class RawDisk : public Device {
public:
    RawDisk(int disk, bool writable) {
        std::wstring path = L"\\\\.\\PhysicalDrive" + std::to_wstring(disk);
        h_ = CreateFileW(path.c_str(), GENERIC_READ | (writable ? GENERIC_WRITE : 0), FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) fail(GetLastError() == ERROR_ACCESS_DENIED ? Err::Access : Err::Io, lastError("cannot open the disk"));
        GET_LENGTH_INFORMATION len{};
        DISK_GEOMETRY_EX geo{};
        if (!control(IOCTL_DISK_GET_LENGTH_INFO, &len, sizeof len) || !control(IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, &geo, sizeof geo)) {
            auto e = lastError("cannot read the disk's size");
            CloseHandle(h_);
            fail(Err::Io, e);
        }
        size_ = u64(len.Length.QuadPart);
        sector_ = physical_ = geo.Geometry.BytesPerSector;
        STORAGE_PROPERTY_QUERY q{};
        q.PropertyId = StorageAccessAlignmentProperty;
        STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR a{};
        if (control(IOCTL_STORAGE_QUERY_PROPERTY, &a, sizeof a, &q, sizeof q) && a.BytesPerPhysicalSector >= sector_) physical_ = a.BytesPerPhysicalSector;
    }
    ~RawDisk() override {
        for (HANDLE v : locked_) CloseHandle(v);
        CloseHandle(h_);
    }
    u32 sector() const { return sector_; }
    std::wstring model() {
        STORAGE_PROPERTY_QUERY q{};
        q.PropertyId = StorageDeviceProperty;
        std::vector<BYTE> b(1024);
        if (!control(IOCTL_STORAGE_QUERY_PROPERTY, b.data(), DWORD(b.size()), &q, sizeof q)) return L"disk";
        auto* d = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(b.data());
        std::wstring s;
        for (DWORD at : {d->VendorIdOffset, d->ProductIdOffset})
            if (at && at < b.size()) for (const char* p = reinterpret_cast<char*>(b.data()) + at; p < reinterpret_cast<char*>(b.data()) + b.size() && *p; p++) s += wchar_t(BYTE(*p));
        size_t e = s.find_last_not_of(L' ');
        return e == std::wstring::npos ? L"disk" : s.substr(0, e + 1);
    }
    u64 size() const override { return size_; }
    u32 physicalSector() const override { return physical_; }
    void read(u64 off, void* buf, size_t len) override { io(off, buf, len, false); }
    void write(u64 off, const void* buf, size_t len) override { io(off, const_cast<void*>(buf), len, true); }
    void flush() override { if (!FlushFileBuffers(h_)) fail(Err::Io, lastError("flushing the disk failed")); }

    // Windows may have attached an unformatted "RAW" volume to the partition. Take it over so nothing else writes there.
    void lockOverlapping(int disk, u64 off, u64 len) {
        wchar_t name[MAX_PATH];
        HANDLE f = FindFirstVolumeW(name, MAX_PATH);
        if (f == INVALID_HANDLE_VALUE) return;
        do {
            std::wstring n = name;
            if (!n.empty() && n.back() == L'\\') n.pop_back();
            HANDLE v = CreateFileW(n.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (v == INVALID_HANDLE_VALUE) continue;
            std::vector<BYTE> b(sizeof(VOLUME_DISK_EXTENTS) + 32 * sizeof(DISK_EXTENT));
            DWORD got = 0;
            bool hit = false;
            if (DeviceIoControl(v, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, b.data(), DWORD(b.size()), &got, nullptr)) {
                auto* e = reinterpret_cast<VOLUME_DISK_EXTENTS*>(b.data());
                for (DWORD i = 0; i < e->NumberOfDiskExtents; i++) {
                    u64 s = u64(e->Extents[i].StartingOffset.QuadPart), z = u64(e->Extents[i].ExtentLength.QuadPart);
                    hit |= int(e->Extents[i].DiskNumber) == disk && s < off + len && off < s + z;
                }
            }
            if (!hit) { CloseHandle(v); continue; }
            if (!DeviceIoControl(v, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &got, nullptr)) {
                auto e = lastError("another program is using this partition");
                CloseHandle(v);
                FindVolumeClose(f);
                fail(Err::Access, e);
            }
            DeviceIoControl(v, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &got, nullptr);
            locked_.push_back(v);
        } while (FindNextVolumeW(f, name, MAX_PATH));
        FindVolumeClose(f);
    }

private:
    // One event per thread lets several reads run at once.
    static HANDLE event() {
        thread_local struct E { HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr); ~E() { CloseHandle(h); } } e;
        return e.h;
    }
    bool control(DWORD code, void* out, DWORD n, void* in = nullptr, DWORD inLen = 0) {
        OVERLAPPED ov{};
        ov.hEvent = event();
        DWORD got = 0;
        if (DeviceIoControl(h_, code, in, inLen, out, n, &got, &ov)) return true;
        return GetLastError() == ERROR_IO_PENDING && GetOverlappedResult(h_, &ov, &got, TRUE);
    }
    void io(u64 off, void* buf, size_t len, bool wr) {
        if (off > size_ || len > size_ - off) fail(Err::Io, "access beyond the end of the disk");
        u8* p = static_cast<u8*>(buf);
        while (len) {
            DWORD n = DWORD(std::min<size_t>(len, 1 << 20)), got = 0;
            OVERLAPPED ov{};
            ov.hEvent = event();
            ov.Offset = DWORD(off);
            ov.OffsetHigh = DWORD(off >> 32);
            BOOL ok = wr ? WriteFile(h_, p, n, nullptr, &ov) : ReadFile(h_, p, n, nullptr, &ov);
            if (!ok && GetLastError() != ERROR_IO_PENDING) fail(Err::Io, lastError(wr ? "writing to the disk failed" : "reading the disk failed"));
            if (!GetOverlappedResult(h_, &ov, &got, TRUE) || !got) fail(Err::Io, lastError(wr ? "writing to the disk failed" : "reading the disk failed"));
            p += got; off += got; len -= got;
        }
    }
    HANDLE h_;
    u64 size_ = 0;
    u32 sector_ = 512, physical_ = 512;
    std::vector<HANDLE> locked_;
};
}  // namespace

std::vector<DiskVolume> scanDisks(bool& denied) {
    std::vector<DiskVolume> out;
    denied = false;
    for (int i = 0; i < 64; i++) {
        try {
            auto raw = std::make_shared<RawDisk>(i, false);
            AlignedDevice dev(raw, raw->sector());
            for (auto& p : findVolumes(dev, raw->sector())) out.push_back({i, raw->model(), raw->size(), raw->sector(), p});
        } catch (const Error& e) {
            denied |= e.code == Err::Access;
        }
    }
    return out;
}
DevicePtr openDisk(const DiskVolume& v, bool writable) {
    auto raw = std::make_shared<RawDisk>(v.disk, writable);
    if (writable) raw->lockOverlapping(v.disk, v.part.offset, v.part.size);
    return std::make_shared<SliceDevice>(std::make_shared<AlignedDevice>(raw, raw->sector()), v.part.offset, v.part.size);
}
}  // namespace hfs
