// Raw disk access on Windows.
#pragma once
#include <string>
#include <vector>
#include "../core/device.h"

namespace hfs {
struct DiskVolume {
    int disk = -1;
    std::wstring model;
    u64 diskSize = 0;
    u32 sector = 512;
    Partition part;
};
std::vector<DiskVolume> scanDisks(bool& accessDenied);
// Opens one volume. When writable, Windows is locked out of that partition for as long as the device lives.
DevicePtr openDisk(const DiskVolume& v, bool writable);
}  // namespace hfs
