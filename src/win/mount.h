// Presents a Volume to Windows through WinFsp.
#pragma once
#include <memory>
#include <string>
#include "../core/volume.h"

namespace hfs {
class Mount {
public:
    virtual ~Mount() = default;
    virtual std::wstring where() const = 0;
};
// drive is like L"H:". Throws Error if WinFsp is missing or refuses.
std::unique_ptr<Mount> mountVolume(std::shared_ptr<Volume> v, const std::wstring& drive);
}  // namespace hfs
