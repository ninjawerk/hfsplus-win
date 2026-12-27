// Byte-addressed block devices. Offsets and lengths may be unaligned.
#pragma once
#include <memory>
#include "common.h"

namespace hfs {
class Device {
public:
    virtual ~Device() = default;
    virtual u64 size() const = 0;
    virtual void read(u64 off, void* buf, size_t len) = 0;
    virtual void write(u64 off, const void* buf, size_t len) = 0;
    virtual void flush() = 0;  // must not return until earlier writes are durable
    virtual u32 physicalSector() const { return 512; }
};
using DevicePtr = std::shared_ptr<Device>;

// A regular image file.
DevicePtr openImage(const std::string& utf8Path, bool writable);

// A window onto another device.
class SliceDevice : public Device {
public:
    SliceDevice(DevicePtr base, u64 off, u64 len);
    u64 size() const override { return len_; }
    void read(u64 off, void* buf, size_t len) override;
    void write(u64 off, const void* buf, size_t len) override;
    void flush() override { base_->flush(); }
    u32 physicalSector() const override { return base_->physicalSector(); }
private:
    void check(u64 off, size_t len) const;
    DevicePtr base_;
    u64 off_, len_;
};

// Turns arbitrary requests into sector-aligned ones with aligned buffers, as raw disks need.
class AlignedDevice : public Device {
public:
    AlignedDevice(DevicePtr base, u32 sector) : base_(std::move(base)), sector_(sector) {}
    u64 size() const override { return base_->size(); }
    void read(u64 off, void* buf, size_t len) override;
    void write(u64 off, const void* buf, size_t len) override;
    void flush() override { base_->flush(); }
    u32 physicalSector() const override { return base_->physicalSector(); }
private:
    DevicePtr base_;
    u32 sector_;
};

struct Partition {
    u64 offset = 0, size = 0;
    std::string scheme;  // "whole disk", "MBR" or "GPT"
    bool caseSensitive = false;
};
// Finds HFS+ volumes by looking for their signature, never by trusting the partition type alone.
std::vector<Partition> findVolumes(Device& dev, u32 sectorSize = 512);
}  // namespace hfs
