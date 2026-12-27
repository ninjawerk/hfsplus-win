#include "mount.h"
#define WIN32_NO_STATUS
#include <winfsp/winfsp.h>
#undef WIN32_NO_STATUS
#include <sddl.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace hfs {
namespace {
constexpr u64 kFileTimeEpoch = 11644473600ull;  // seconds from 1601 to 1970

struct Fs {
    std::shared_ptr<Volume> vol;
    PSECURITY_DESCRIPTOR sd = nullptr;
    ULONG sdSize = 0;
    std::u16string label;
    // Open files, by ID, with the path WinFsp knows them by.
    struct Use { std::u16string path; int count = 0; };
    std::mutex useLock;
    std::condition_variable useDone;
    std::unordered_map<u32, Use> uses;
};
struct Handle {
    NodePtr node;
    u32 useId = 0;             // key into Fs::uses, 0 for folders and hard links
    PVOID dirBuffer = nullptr;
};
Fs& fs(FSP_FILE_SYSTEM* f) { return *static_cast<Fs*>(f->UserContext); }
Handle& handle(PVOID p) { return *static_cast<Handle*>(p); }

NTSTATUS status(const Error& e) {
    switch (e.code) {
        case Err::NotFound: return STATUS_OBJECT_NAME_NOT_FOUND;
        case Err::Exists: return STATUS_OBJECT_NAME_COLLISION;
        case Err::NoSpace: return STATUS_DISK_FULL;
        case Err::Io: return STATUS_IO_DEVICE_ERROR;
        case Err::Corrupt: return STATUS_FILE_CORRUPT_ERROR;
        case Err::NotEmpty: return STATUS_DIRECTORY_NOT_EMPTY;
        case Err::IsDir: return STATUS_FILE_IS_A_DIRECTORY;
        case Err::NotDir: return STATUS_NOT_A_DIRECTORY;
        case Err::ReadOnly: return STATUS_MEDIA_WRITE_PROTECTED;
        case Err::Unsupported: return STATUS_NOT_SUPPORTED;
        case Err::Invalid: return STATUS_INVALID_PARAMETER;
        case Err::NameTooLong: return STATUS_OBJECT_NAME_INVALID;
        case Err::Access: return STATUS_ACCESS_DENIED;
    }
    return STATUS_UNSUCCESSFUL;
}
template <class F> NTSTATUS guard(F&& f) {
    try { return f(); }
    catch (const Error& e) { return status(e); }
    catch (const std::bad_alloc&) { return STATUS_INSUFFICIENT_RESOURCES; }
    catch (...) { return STATUS_UNSUCCESSFUL; }
}
u64 toFileTime(u32 t) { return t ? u64(i64(t) - kMacEpoch + i64(kFileTimeEpoch)) * 10000000 : 0; }
u32 fromFileTime(u64 t) { return u32(std::clamp<i64>(i64(t / 10000000) - i64(kFileTimeEpoch) + kMacEpoch, 1, 0xFFFFFFFFll)); }
std::u16string_view view(PCWSTR s) { return reinterpret_cast<const char16_t*>(s); }

// --- symbolic links ------------------------------------------------------------

// Turns a macOS link target into path parts, and says whether it starts at the volume's root.
std::vector<std::u16string> targetParts(Fs& f, const std::string& target, bool& rooted) {
    std::string t = target, self = "/Volumes/" + utf8(f.label);
    rooted = !t.empty() && t[0] == '/';
    if (t.compare(0, self.size(), self) == 0 && (t.size() == self.size() || t[self.size()] == '/')) t.erase(0, self.size());
    std::vector<std::u16string> out;
    for (size_t a = 0; a < t.size();) {
        size_t b = std::min(t.find('/', a), t.size());
        if (b > a) {
            auto p = utf16(std::string_view(t).substr(a, b - a));
            for (auto& c : p) if (c == ':') c = '/';   // macOS swaps these two between disk and screen
            out.push_back(p == u"." || p == u".." ? p : toWindows(decompose(p)));
        }
        a = b + 1;
    }
    return out;
}
struct Resolved { Entry e; std::u16string path; };

Entry rootEntry() {
    Entry e;
    e.info.id = kRootId;
    e.info.kind = Kind::Folder;
    return e;
}
bool linkIsFolder(Fs& f, const Entry& link, int depth = 0) {
    if (depth > 8) return false;
    try {
        bool rooted;
        auto parts = targetParts(f, f.vol->readLink(link.info.id), rooted);
        std::vector<Entry> stack{rootEntry()};
        if (!rooted) {
            // Only the chain of parents matters for "..", and folders know theirs.
            std::vector<u32> up;
            for (u32 id = link.parent; id != kRootId && up.size() < 256;) { up.push_back(id); id = f.vol->parentOf(id); }
            for (auto it = up.rbegin(); it != up.rend(); ++it) { Entry e = rootEntry(); e.info.id = *it; stack.push_back(e); }
        }
        for (auto& p : parts) {
            if (p == u".") continue;
            if (p == u"..") { if (stack.size() > 1) stack.pop_back(); continue; }
            if (stack.back().info.kind != Kind::Folder) return false;
            auto e = f.vol->lookup(stack.back().info.id, p);
            if (!e) return false;
            if (e->info.kind == Kind::Symlink) {
                if (!linkIsFolder(f, *e, depth + 1)) return false;
                if (&p == &parts.back()) return true;
                return false;   // a chain through another link: shown as a file link
            }
            stack.push_back(*e);
        }
        return stack.back().info.kind == Kind::Folder;
    } catch (const Error&) { return false; }
}

void fill(Fs& f, const Entry& e, FSP_FSCTL_FILE_INFO* o) {
    std::memset(o, 0, sizeof *o);
    const Info& i = e.info;
    UINT32 a = 0;
    if (i.kind == Kind::Folder) a |= FILE_ATTRIBUTE_DIRECTORY;
    if (i.kind == Kind::Symlink) {
        a |= FILE_ATTRIBUTE_REPARSE_POINT;
        if (linkIsFolder(f, e)) a |= FILE_ATTRIBUTE_DIRECTORY;
        o->ReparseTag = IO_REPARSE_TAG_SYMLINK;
    }
    if (i.readOnly) a |= FILE_ATTRIBUTE_READONLY;
    if (i.hidden) a |= FILE_ATTRIBUTE_HIDDEN;
    o->FileAttributes = a ? a : FILE_ATTRIBUTE_NORMAL;
    if (i.kind == Kind::File) {
        o->FileSize = i.size;
        o->AllocationSize = std::max(i.allocated, i.size);
    }
    o->CreationTime = toFileTime(i.created);
    o->LastWriteTime = toFileTime(i.modified);
    o->LastAccessTime = toFileTime(i.accessed ? i.accessed : i.modified);
    o->ChangeTime = toFileTime(i.changed ? i.changed : i.modified);
    o->IndexNumber = i.id;
}
void fill(Fs& f, const NodePtr& n, FSP_FSCTL_FILE_INFO* o) { fill(f, f.vol->entryOf(n), o); }

// Finds a path. On failure sets st to the right "not found" code.
std::optional<Resolved> resolve(Fs& f, PCWSTR path, NTSTATUS& st) {
    auto p = view(path);
    Resolved r{rootEntry(), u"\\"};
    for (size_t a = 1; a < p.size();) {
        size_t b = std::min(p.find(u'\\', a), p.size());
        if (b > a) {
            auto e = f.vol->lookup(r.e.info.id, p.substr(a, b - a));
            bool last = b >= p.size();
            if (!e || (!last && e->info.kind != Kind::Folder)) {
                st = last ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND;
                return std::nullopt;
            }
            r.e = *e;
            if (r.path.size() > 1) r.path += u'\\';
            r.path += e->shown;
        }
        a = b + 1;
    }
    return r;
}
void splitPath(PCWSTR path, std::wstring& parent, std::u16string& name) {
    std::wstring p = path;
    while (p.size() > 1 && p.back() == L'\\') p.pop_back();
    size_t s = p.rfind(L'\\');
    name = std::u16string(view(p.c_str() + s + 1));
    parent = s ? p.substr(0, s) : L"\\";
}
bool sameForWindows(std::u16string_view a, std::u16string_view b) {
    return CompareStringOrdinal(reinterpret_cast<PCWSTR>(a.data()), int(a.size()), reinterpret_cast<PCWSTR>(b.data()), int(b.size()), TRUE) == CSTR_EQUAL;
}
// Tells WinFsp the proper spelling of an opened path. WinFsp identifies and caches files by that
// name, and only lets it differ in case from the request, but HFS+ also treats composed and
// decomposed accents as equal. redirectSpelling() sends requests to the name already in use, so a
// conflict here is rare. Refusing it keeps Windows from caching one file twice.
NTSTATUS identify(Fs& f, Handle& h, const Entry& e, const std::u16string& proper, PCWSTR requested, FSP_FSCTL_FILE_INFO* info) {
    std::u16string asked(view(requested));
    const std::u16string& name = sameForWindows(proper, asked) ? proper : asked;
    if (e.info.kind != Kind::Folder && !e.info.hardLink) {
        std::unique_lock l(f.useLock);
        // Windows closes files slightly later than programs do, so allow for that.
        bool free = f.useDone.wait_for(l, std::chrono::seconds(2), [&] {
            auto it = f.uses.find(e.info.id);
            return it == f.uses.end() || sameForWindows(it->second.path, name);
        });
        if (!free) return STATUS_SHARING_VIOLATION;
        auto& u = f.uses[e.info.id];
        u.path = name;
        u.count++;
        h.useId = e.info.id;
    }
    auto* o = FspFileSystemGetOpenFileInfo(info);
    size_t n = name.size() * 2;
    if (n > o->NormalizedNameSize) return STATUS_OBJECT_NAME_INVALID;
    std::memcpy(o->NormalizedName, name.data(), n);
    o->NormalizedNameSize = UINT16(n);
    return STATUS_SUCCESS;
}
void discard(Fs& f, Handle* p) {
    std::unique_ptr<Handle> h(p);
    if (h->useId) {
        std::lock_guard l(f.useLock);
        auto it = f.uses.find(h->useId);
        if (it != f.uses.end() && --it->second.count == 0) { f.uses.erase(it); f.useDone.notify_all(); }
    }
    f.vol->close(h->node);
}

NTSTATUS linkData(Fs& f, u32 id, PVOID buffer, PSIZE_T size) {
    bool rooted;
    auto parts = targetParts(f, f.vol->readLink(id), rooted);
    std::u16string t;
    for (auto& p : parts) { if (rooted || !t.empty()) t += u'\\'; t += p; }
    if (t.empty()) t = rooted ? u"\\" : u".";
    USHORT n = USHORT(t.size() * 2);
    size_t need = FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer) + 2 * size_t(n);
    if (!buffer) { if (size) *size = need; return STATUS_SUCCESS; }
    if (*size < need) return STATUS_BUFFER_TOO_SMALL;
    auto* r = static_cast<REPARSE_DATA_BUFFER*>(buffer);
    std::memset(r, 0, need);
    r->ReparseTag = IO_REPARSE_TAG_SYMLINK;
    r->ReparseDataLength = USHORT(need - FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer));
    auto& s = r->SymbolicLinkReparseBuffer;
    s.SubstituteNameLength = s.PrintNameLength = n;
    s.PrintNameOffset = n;
    s.Flags = 1;  // relative
    std::memcpy(s.PathBuffer, t.data(), n);
    std::memcpy(reinterpret_cast<BYTE*>(s.PathBuffer) + n, t.data(), n);
    *size = need;
    return STATUS_SUCCESS;
}
NTSTATUS linkByName(FSP_FILE_SYSTEM* F, PVOID, PWSTR name, BOOLEAN, PVOID buffer, PSIZE_T size) {
    return guard([&]() -> NTSTATUS {
        NTSTATUS st;
        auto r = resolve(fs(F), name, st);
        if (!r) return st;
        if (r->e.info.kind != Kind::Symlink) return STATUS_NOT_A_REPARSE_POINT;
        return linkData(fs(F), r->e.info.id, buffer, size);
    });
}

// --- WinFsp callbacks -------------------------------------------------------------

NTSTATUS GetVolumeInfo(FSP_FILE_SYSTEM* F, FSP_FSCTL_VOLUME_INFO* o) {
    return guard([&] {
        auto s = fs(F).vol->stats();
        o->TotalSize = s.total;
        o->FreeSize = s.free;
        auto l = compose(fs(F).label);
        size_t n = std::min<size_t>(l.size(), 32);
        std::memcpy(o->VolumeLabel, l.data(), n * 2);
        o->VolumeLabelLength = UINT16(n * 2);
        return STATUS_SUCCESS;
    });
}
NTSTATUS copySd(Fs& f, PSECURITY_DESCRIPTOR sd, SIZE_T* size) {
    if (!size) return STATUS_SUCCESS;
    SIZE_T have = *size;
    *size = f.sdSize;
    if (have < f.sdSize) return STATUS_BUFFER_OVERFLOW;
    if (sd) std::memcpy(sd, f.sd, f.sdSize);
    return STATUS_SUCCESS;
}
NTSTATUS GetSecurityByName(FSP_FILE_SYSTEM* F, PWSTR name, PUINT32 attrs, PSECURITY_DESCRIPTOR sd, SIZE_T* size) {
    return guard([&]() -> NTSTATUS {
        NTSTATUS st;
        auto r = resolve(fs(F), name, st);
        if (!r) {
            if (FspFileSystemFindReparsePoint(F, linkByName, nullptr, name, attrs)) return STATUS_REPARSE;
            return st;
        }
        if (attrs) { FSP_FSCTL_FILE_INFO i; fill(fs(F), r->e, &i); *attrs = i.FileAttributes; }
        return copySd(fs(F), sd, size);
    });
}
NTSTATUS Create(FSP_FILE_SYSTEM* F, PWSTR name, UINT32 options, UINT32, UINT32 attrs, PSECURITY_DESCRIPTOR, UINT64, PVOID* ctx, FSP_FSCTL_FILE_INFO* info) {
    return guard([&]() -> NTSTATUS {
        Fs& f = fs(F);
        std::wstring dir;
        std::u16string leaf;
        splitPath(name, dir, leaf);
        NTSTATUS st;
        auto up = resolve(f, dir.c_str(), st);
        if (!up) return st == STATUS_OBJECT_NAME_NOT_FOUND ? STATUS_OBJECT_PATH_NOT_FOUND : st;
        u32 id = f.vol->create(up->e.info.id, leaf, options & FILE_DIRECTORY_FILE);
        auto h = std::make_unique<Handle>();
        h->node = f.vol->open(id);
        Volume::Change c;
        if (attrs & FILE_ATTRIBUTE_HIDDEN) c.hidden = true;
        if (attrs & FILE_ATTRIBUTE_READONLY && !(options & FILE_DIRECTORY_FILE)) c.readOnly = true;
        if (c.hidden || c.readOnly) f.vol->setInfo(h->node, c);
        fill(f, h->node, info);
        auto e = f.vol->entryOf(h->node);
        st = identify(f, *h, e, (up->path.size() > 1 ? up->path : u"") + u"\\" + e.shown, name, info);
        if (!NT_SUCCESS(st)) { discard(f, h.release()); return st; }
        *ctx = h.release();
        return STATUS_SUCCESS;
    });
}
NTSTATUS Open(FSP_FILE_SYSTEM* F, PWSTR name, UINT32, UINT32, PVOID* ctx, FSP_FSCTL_FILE_INFO* info) {
    return guard([&]() -> NTSTATUS {
        NTSTATUS st;
        auto r = resolve(fs(F), name, st);
        if (!r) return st;
        auto h = std::make_unique<Handle>();
        h->node = fs(F).vol->open(r->e.info.id);
        fill(fs(F), r->e, info);
        st = identify(fs(F), *h, r->e, r->path, name, info);
        if (!NT_SUCCESS(st)) { discard(fs(F), h.release()); return st; }
        *ctx = h.release();
        return STATUS_SUCCESS;
    });
}
Volume::Change attrChange(UINT32 a) {
    Volume::Change c;
    c.readOnly = (a & FILE_ATTRIBUTE_READONLY) != 0;
    c.hidden = (a & FILE_ATTRIBUTE_HIDDEN) != 0;
    return c;
}
NTSTATUS Overwrite(FSP_FILE_SYSTEM* F, PVOID ctx, UINT32 attrs, BOOLEAN replace, UINT64, FSP_FSCTL_FILE_INFO* info) {
    return guard([&] {
        auto& n = handle(ctx).node;
        fs(F).vol->resize(n, 0);
        if (replace || attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN)) {
            auto c = attrChange(attrs);
            if (!replace) { if (!*c.readOnly) c.readOnly.reset(); if (!*c.hidden) c.hidden.reset(); }
            fs(F).vol->setInfo(n, c);
        }
        fill(fs(F), n, info);
        return STATUS_SUCCESS;
    });
}
VOID Cleanup(FSP_FILE_SYSTEM* F, PVOID ctx, PWSTR, ULONG flags) {
    if (flags & FspCleanupDelete) guard([&] { fs(F).vol->remove(handle(ctx).node); return STATUS_SUCCESS; });
}
VOID Close(FSP_FILE_SYSTEM* F, PVOID ctx) {
    FspFileSystemDeleteDirectoryBuffer(&handle(ctx).dirBuffer);
    guard([&] { discard(fs(F), static_cast<Handle*>(ctx)); return STATUS_SUCCESS; });
}
NTSTATUS Read(FSP_FILE_SYSTEM* F, PVOID ctx, PVOID buf, UINT64 off, ULONG len, PULONG got) {
    return guard([&]() -> NTSTATUS {
        *got = ULONG(fs(F).vol->read(handle(ctx).node, off, buf, len));
        return *got || !len ? STATUS_SUCCESS : STATUS_END_OF_FILE;
    });
}
NTSTATUS Write(FSP_FILE_SYSTEM* F, PVOID ctx, PVOID buf, UINT64 off, ULONG len, BOOLEAN atEnd, BOOLEAN constrained, PULONG got, FSP_FSCTL_FILE_INFO* info) {
    return guard([&] {
        auto mode = constrained ? Volume::Write::WithinSize : atEnd ? Volume::Write::Append : Volume::Write::Normal;
        *got = ULONG(fs(F).vol->write(handle(ctx).node, off, buf, len, mode));
        fill(fs(F), handle(ctx).node, info);
        return STATUS_SUCCESS;
    });
}
NTSTATUS Flush(FSP_FILE_SYSTEM* F, PVOID ctx, FSP_FSCTL_FILE_INFO* info) {
    return guard([&] {
        if (!fs(F).vol->readOnly()) fs(F).vol->sync();
        if (ctx) fill(fs(F), handle(ctx).node, info);
        return STATUS_SUCCESS;
    });
}
NTSTATUS GetFileInfo(FSP_FILE_SYSTEM* F, PVOID ctx, FSP_FSCTL_FILE_INFO* info) {
    return guard([&] { fill(fs(F), handle(ctx).node, info); return STATUS_SUCCESS; });
}
NTSTATUS SetBasicInfo(FSP_FILE_SYSTEM* F, PVOID ctx, UINT32 attrs, UINT64 created, UINT64 accessed, UINT64 written, UINT64, FSP_FSCTL_FILE_INFO* info) {
    return guard([&] {
        Volume::Change c;
        if (attrs != INVALID_FILE_ATTRIBUTES) c = attrChange(attrs);
        if (created) c.created = fromFileTime(created);
        if (accessed) c.accessed = fromFileTime(accessed);
        if (written) c.modified = fromFileTime(written);
        fs(F).vol->setInfo(handle(ctx).node, c);
        fill(fs(F), handle(ctx).node, info);
        return STATUS_SUCCESS;
    });
}
NTSTATUS SetFileSize(FSP_FILE_SYSTEM* F, PVOID ctx, UINT64 size, BOOLEAN allocation, FSP_FSCTL_FILE_INFO* info) {
    return guard([&] {
        auto& n = handle(ctx).node;
        if (!allocation || size < fs(F).vol->info(n).size) fs(F).vol->resize(n, size);
        fill(fs(F), n, info);
        return STATUS_SUCCESS;
    });
}
NTSTATUS CanDelete(FSP_FILE_SYSTEM* F, PVOID ctx, PWSTR) {
    return guard([&] { fs(F).vol->checkDelete(handle(ctx).node); return STATUS_SUCCESS; });
}
NTSTATUS Rename(FSP_FILE_SYSTEM* F, PVOID ctx, PWSTR from, PWSTR to, BOOLEAN replace) {
    return guard([&]() -> NTSTATUS {
        std::wstring dir;
        std::u16string leaf;
        splitPath(to, dir, leaf);
        NTSTATUS st;
        auto up = resolve(fs(F), dir.c_str(), st);
        if (!up) return STATUS_OBJECT_PATH_NOT_FOUND;
        Handle& h = handle(ctx);
        fs(F).vol->rename(h.node, up->e.info.id, leaf, replace);
        // WinFsp now knows this item, and anything open inside it, by the new name.
        std::u16string_view old = view(from);
        std::lock_guard l(fs(F).useLock);
        for (auto& [id, u] : fs(F).uses)
            if (id == h.useId) u.path = view(to);
            else if (u.path.size() > old.size() && u.path[old.size()] == u'\\' && sameForWindows(std::u16string_view(u.path).substr(0, old.size()), old))
                u.path = std::u16string(view(to)) + u.path.substr(old.size());
        return STATUS_SUCCESS;
    });
}
NTSTATUS GetSecurity(FSP_FILE_SYSTEM* F, PVOID, PSECURITY_DESCRIPTOR sd, SIZE_T* size) { return copySd(fs(F), sd, size); }
// HFS+ has no Windows permissions. Accepting and ignoring them keeps copies and installers working.
NTSTATUS SetSecurity(FSP_FILE_SYSTEM*, PVOID, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR) { return STATUS_SUCCESS; }

NTSTATUS ReadDirectory(FSP_FILE_SYSTEM* F, PVOID ctx, PWSTR, PWSTR marker, PVOID buf, ULONG len, PULONG got) {
    return guard([&]() -> NTSTATUS {
        Handle& h = handle(ctx);
        NTSTATUS st = STATUS_SUCCESS;
        if (FspFileSystemAcquireDirectoryBuffer(&h.dirBuffer, !marker, &st)) {
            struct Release { PVOID* b; ~Release() { FspFileSystemReleaseDirectoryBuffer(b); } } release{&h.dirBuffer};
            alignas(FSP_FSCTL_DIR_INFO) BYTE raw[sizeof(FSP_FSCTL_DIR_INFO) + 600];
            auto* d = reinterpret_cast<FSP_FSCTL_DIR_INFO*>(raw);
            auto add = [&](const Entry& e, std::u16string_view name) {
                size_t n = std::min<size_t>(name.size(), 290) * 2;
                std::memset(raw, 0, sizeof raw);
                d->Size = UINT16(sizeof(FSP_FSCTL_DIR_INFO) + n);
                fill(fs(F), e, &d->FileInfo);
                std::memcpy(d->FileNameBuf, name.data(), n);
                return FspFileSystemFillDirectoryBuffer(&h.dirBuffer, d, &st) != FALSE;
            };
            u32 id = fs(F).vol->info(h.node).id;
            bool ok = true;
            if (id != kRootId) { Entry self = fs(F).vol->entryOf(h.node); ok = add(self, u".") && add(self, u".."); }
            if (ok) for (auto& e : fs(F).vol->list(id)) if (!add(e, e.shown)) break;
        }
        if (!NT_SUCCESS(st)) return st;
        FspFileSystemReadDirectoryBuffer(&h.dirBuffer, marker, buf, len, got);
        return STATUS_SUCCESS;
    });
}
NTSTATUS ResolveReparsePoints(FSP_FILE_SYSTEM* F, PWSTR name, UINT32 index, BOOLEAN last, PIO_STATUS_BLOCK io, PVOID buf, PSIZE_T size) {
    return FspFileSystemResolveReparsePoints(F, linkByName, nullptr, name, index, last, io, buf, size);
}
NTSTATUS GetReparsePoint(FSP_FILE_SYSTEM* F, PVOID ctx, PWSTR, PVOID buf, PSIZE_T size) {
    return guard([&]() -> NTSTATUS {
        Info i = fs(F).vol->info(handle(ctx).node);
        return i.kind == Kind::Symlink ? linkData(fs(F), i.id, buf, size) : STATUS_NOT_A_REPARSE_POINT;
    });
}

// The spelling to use for a path: the one in use if the file is open, else as listed for what
// exists, and composed for the rest.
std::u16string properPath(Fs& f, std::u16string_view p) {
    std::u16string out;
    u32 folder = kRootId, last = 0;
    for (size_t a = 1; a < p.size();) {
        size_t b = std::min(p.find(u'\\', a), p.size());
        auto part = p.substr(a, b - a);
        std::optional<Entry> e;
        if (folder && !part.empty()) e = f.vol->lookup(folder, part);
        last = e ? e->info.id : 0;
        folder = e && e->info.kind == Kind::Folder ? last : 0;
        out += u'\\';
        out += e ? e->shown : toWindows(toDisk(part));
        a = b + 1;
    }
    std::u16string used;
    {
        std::lock_guard l(f.useLock);
        if (auto it = f.uses.find(last); it != f.uses.end()) used = it->second.path;
    }
    if (!used.empty() && !sameForWindows(used, out)) {
        NTSTATUS st;   // follow it only if it still leads to the same file
        auto r = resolve(f, reinterpret_cast<PCWSTR>(used.c_str()), st);
        if (r && r->e.info.id == last) return used;
    }
    return out;
}
// Runs before WinFsp's own handling of every open and create. A name written with other but
// equivalent accents is answered with a link to the proper one, so each file has one identity.
NTSTATUS redirectSpelling(FSP_FILE_SYSTEM* F, FSP_FSCTL_TRANSACT_REQ* q, FSP_FSCTL_TRANSACT_RSP* a) {
    auto asked = view(reinterpret_cast<PCWSTR>(q->Buffer));
    bool plain = std::all_of(asked.begin(), asked.end(), [](char16_t c) { return c < 0x80; });
    if (!plain && !q->Req.Create.NamedStream) {
        std::u16string proper;
        NTSTATUS st = guard([&] {
            if (q->Req.Create.OpenTargetDirectory) {   // a rename; its new name is taken as it is
                size_t s = asked.rfind(u'\\');
                proper = properPath(fs(F), asked.substr(0, s));
                proper += asked.substr(s);
            } else proper = properPath(fs(F), asked);
            return STATUS_SUCCESS;
        });
        size_t n = proper.size() * 2, head = FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer);
        if (NT_SUCCESS(st) && n && n <= FSP_FSCTL_TRANSACT_PATH_SIZEMAX && !sameForWindows(proper, asked)) {
            auto* d = reinterpret_cast<REPARSE_DATA_BUFFER*>(a->Buffer);
            std::memset(d, 0, head);
            d->ReparseTag = IO_REPARSE_TAG_SYMLINK;
            d->ReparseDataLength = USHORT(head + 2 * n - FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer));
            auto& l = d->SymbolicLinkReparseBuffer;
            l.SubstituteNameLength = l.PrintNameLength = l.PrintNameOffset = USHORT(n);
            l.Flags = 1;   // within this volume
            std::memcpy(l.PathBuffer, proper.data(), n);
            std::memcpy(reinterpret_cast<BYTE*>(l.PathBuffer) + n, proper.data(), n);
            a->Size = UINT16(sizeof *a + head + 2 * n);
            a->Rsp.Create.Reparse.Buffer.Offset = 0;
            a->Rsp.Create.Reparse.Buffer.Size = UINT16(head + 2 * n);
            a->IoStatus.Information = IO_REPARSE_TAG_SYMLINK;
            return STATUS_REPARSE;
        }
    }
    return FspFileSystemOpCreate(F, q, a);
}

const FSP_FILE_SYSTEM_INTERFACE kInterface = [] {
    FSP_FILE_SYSTEM_INTERFACE i{};
    i.GetVolumeInfo = GetVolumeInfo;
    i.GetSecurityByName = GetSecurityByName;
    i.Create = Create;
    i.Open = Open;
    i.Overwrite = Overwrite;
    i.Cleanup = Cleanup;
    i.Close = Close;
    i.Read = Read;
    i.Write = Write;
    i.Flush = Flush;
    i.GetFileInfo = GetFileInfo;
    i.SetBasicInfo = SetBasicInfo;
    i.SetFileSize = SetFileSize;
    i.CanDelete = CanDelete;
    i.Rename = Rename;
    i.GetSecurity = GetSecurity;
    i.SetSecurity = SetSecurity;
    i.ReadDirectory = ReadDirectory;
    i.ResolveReparsePoints = ResolveReparsePoints;
    i.GetReparsePoint = GetReparsePoint;
    return i;
}();

class WinMount : public Mount {
public:
    WinMount(std::shared_ptr<Volume> v, const std::wstring& drive) {
        if (!NT_SUCCESS(FspLoad(nullptr))) fail(Err::Unsupported, "WinFsp is not installed. Get it from https://winfsp.dev/rel/ and try again.");
        fs_.vol = std::move(v);
        fs_.label = fs_.vol->label();
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;WD)", SDDL_REVISION_1, &fs_.sd, &fs_.sdSize))
            fail(Err::Io, "cannot create the access rule for the drive");
        FSP_FSCTL_VOLUME_PARAMS p{};
        p.Version = sizeof p;
        u32 block = fs_.vol->stats().blockSize;
        p.SectorSize = 512;
        p.SectorsPerAllocationUnit = UINT16(std::min(block / 512, 128u));
        p.MaxComponentLength = 255;
        p.VolumeCreationTime = toFileTime(fs_.vol->createDate());
        p.VolumeSerialNumber = fs_.vol->createDate();
        p.FileInfoTimeout = INFINITE;   // nobody else can change the disk while it is mounted here
        p.CasePreservedNames = 1;
        p.UnicodeOnDisk = 1;
        p.ReparsePoints = 1;
        p.ReadOnlyVolume = fs_.vol->readOnly();
        p.PostCleanupWhenModifiedOnly = 1;
        p.FlushAndPurgeOnCleanup = 1;   // closed files reach the disk promptly
        p.UmFileContextIsUserContext2 = 1;
        wcscpy_s(p.FileSystemName, L"HFS+");
        NTSTATUS st = FspFileSystemCreate(const_cast<PWSTR>(L"" FSP_FSCTL_DISK_DEVICE_NAME), &p, &kInterface, &f_);
        if (!NT_SUCCESS(st)) stop("WinFsp could not create the drive", st);
        f_->UserContext = &fs_;
        FspFileSystemSetOperation(f_, FspFsctlTransactCreateKind, redirectSpelling);
        // The mount manager makes the letter visible to every program, not only elevated ones.
        std::wstring global = L"\\\\.\\" + drive;
        st = FspFileSystemSetMountPoint(f_, global.data());
        if (!NT_SUCCESS(st)) { std::wstring local = drive; st = FspFileSystemSetMountPoint(f_, local.data()); }
        if (!NT_SUCCESS(st)) stop("the drive letter could not be used", st);
        st = FspFileSystemStartDispatcher(f_, 0);
        if (!NT_SUCCESS(st)) stop("WinFsp could not start", st);
        where_ = drive;
    }
    ~WinMount() override {
        if (f_) {
            // Ask Windows to hand over anything it still holds for files that are open.
            HANDLE h = CreateFileW((L"\\\\.\\" + where_).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) { FlushFileBuffers(h); CloseHandle(h); }
            FspFileSystemStopDispatcher(f_);
            FspFileSystemDelete(f_);
        }
        if (fs_.sd) LocalFree(fs_.sd);
    }
    std::wstring where() const override { return where_; }
private:
    [[noreturn]] void stop(const char* what, NTSTATUS st) {
        if (f_) { FspFileSystemDelete(f_); f_ = nullptr; }
        LocalFree(fs_.sd);
        fs_.sd = nullptr;
        char hex[16];
        snprintf(hex, sizeof hex, "%08lX", static_cast<unsigned long>(st));
        fail(Err::Io, std::string(what) + " (status " + hex + ")");
    }
    Fs fs_;
    FSP_FILE_SYSTEM* f_ = nullptr;
    std::wstring where_;
};
}  // namespace

std::unique_ptr<Mount> mountVolume(std::shared_ptr<Volume> v, const std::wstring& drive) { return std::make_unique<WinMount>(std::move(v), drive); }
}  // namespace hfs
