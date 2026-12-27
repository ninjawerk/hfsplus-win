// hfsplus.exe: finds HFS+ disks and shows them as drive letters until told to stop.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <powrprof.h>
#include <shellapi.h>
#include <atomic>
#include <iostream>
#include <thread>
#include "disk.h"
#include "mount.h"
using namespace hfs;

namespace {
HANDLE stopEvent, doneEvent;
std::vector<std::shared_ptr<Volume>> volumes;

std::string narrow(const std::wstring& w) {
    return utf8(std::u16string(reinterpret_cast<const char16_t*>(w.data()), w.size()));
}
BOOL WINAPI onConsole(DWORD) {
    SetEvent(stopEvent);
    WaitForSingleObject(doneEvent, 30000);   // Windows ends the process when this returns
    return TRUE;
}
ULONG CALLBACK onPower(PVOID, ULONG type, PVOID) {
    if (type == PBT_APMSUSPEND) for (auto& v : volumes) try { if (!v->readOnly()) v->sync(); } catch (const Error&) {}
    return 0;
}
std::wstring freeLetter() {
    DWORD used = GetLogicalDrives();
    for (wchar_t c : std::wstring(L"HIJKLMNOPQRSTUVWXYZGFED")) if (!(used & (1u << (c - L'A')))) return std::wstring(1, c) + L":";
    fail(Err::NoSpace, "no free drive letter");
}
std::string size(u64 n) {
    char b[32];
    snprintf(b, sizeof b, n >= 1000000000000ull ? "%.1f TB" : "%.1f GB", double(n) / (n >= 1000000000000ull ? 1e12 : 1e9));
    return b;
}
void usage() {
    std::cout << "usage: hfsplus [options]\n"
                 "  --list            show HFS+ volumes and quit; changes nothing\n"
                 "  --read-only       never write to the disk\n"
                 "  --drive X         use this drive letter (first volume found)\n"
                 "  --image FILE      use a disk image instead of real disks\n"
                 "  --disk N          use only physical disk N\n";
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    bool readOnly = false, listOnly = false;
    std::wstring drive, image;
    int disk = -1;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        bool more = i + 1 < argc;
        if (a == L"--read-only") readOnly = true;
        else if (a == L"--list") listOnly = true;
        else if (a == L"--drive" && more && iswalpha(argv[i + 1][0])) drive = std::wstring(1, wchar_t(towupper(argv[++i][0]))) + L":";
        else if (a == L"--image" && more) image = argv[++i];
        else if (a == L"--disk" && more) disk = _wtoi(argv[++i]);
        else { usage(); return a == L"--help" ? 0 : 2; }
    }
    DWORD ids[2];
    bool ownWindow = GetConsoleProcessList(ids, 2) == 1;   // started by double-click
    auto finish = [&](int rc) {
        if (ownWindow) { std::cout << "\nPress Enter to close.\n"; std::string s; std::getline(std::cin, s); }
        return rc;
    };
    std::cout << "HFS+ for Windows\nWinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos, https://github.com/winfsp/winfsp\n\n";
    stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::vector<std::unique_ptr<Mount>> mounts;
    try {
        std::vector<std::pair<std::string, DevicePtr>> found;
        if (!image.empty()) {
            auto dev = openImage(narrow(image), !readOnly && !listOnly);
            for (auto& p : findVolumes(*dev)) found.push_back({"image", std::make_shared<SliceDevice>(dev, p.offset, p.size)});
        } else {
            bool denied;
            for (auto& v : scanDisks(denied)) {
                if (disk >= 0 && v.disk != disk) continue;
                std::string what = "disk " + std::to_string(v.disk) + ", " + narrow(v.model) + ", " + size(v.part.size);
                if (listOnly) std::cout << what << " (" << v.part.scheme << ", " << (v.part.caseSensitive ? "case-sensitive HFS+" : "HFS+") << ")\n";
                else found.push_back({what, openDisk(v, !readOnly)});
            }
            if (denied && found.empty()) std::cout << "Some disks could not be opened. Run this as administrator.\n";
        }
        if (listOnly) return finish(0);
        if (found.empty()) { std::cout << "No HFS+ volume found. Connect the disk and start this again.\n"; return finish(1); }
        for (auto& [what, dev] : found) {
            try {
                auto v = std::make_shared<Volume>(dev, Volume::Options{readOnly});
                auto m = mountVolume(v, drive.empty() ? freeLetter() : drive);
                drive.clear();
                std::cout << utf8(compose(v->label())) << " is now drive " << narrow(m->where()) << "  (" << what << ")\n";
                if (v->replayed()) std::cout << "  The disk was not ejected last time; its journal was replayed.\n";
                if (v->readOnly()) std::cout << "  Read-only: " << v->readOnlyReason() << "\n";
                volumes.push_back(v);
                mounts.push_back(std::move(m));
            } catch (const Error& e) { std::cout << "Could not mount " << what << ": " << e.what() << "\n"; }
        }
        if (mounts.empty()) return finish(1);
    } catch (const Error& e) {
        std::cout << "Error: " << e.what() << "\n";
        return finish(1);
    }
    SetConsoleCtrlHandler(onConsole, TRUE);
    DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS power{onPower, nullptr};
    HPOWERNOTIFY notify = nullptr;
    PowerRegisterSuspendResumeNotification(DEVICE_NOTIFY_CALLBACK, &power, &notify);

    std::cout << "\nPress Enter to eject. Unplug the disk only after this window says it is safe.\n" << std::flush;
    std::thread([] { std::string s; if (std::getline(std::cin, s)) SetEvent(stopEvent); }).detach();
    std::vector<bool> warned(volumes.size());
    while (WaitForSingleObject(stopEvent, 3000) == WAIT_TIMEOUT)
        for (size_t i = 0; i < volumes.size(); i++) {
            if (volumes[i]->readOnly() || warned[i]) continue;
            try { volumes[i]->sync(); }
            catch (const Error& e) { warned[i] = true; std::cout << "\nWARNING: recent changes may not have been saved: " << e.what() << "\n" << std::flush; }
        }
    std::cout << "Ejecting...\n" << std::flush;
    if (notify) PowerUnregisterSuspendResumeNotification(notify);
    int rc = 0;
    mounts.clear();   // stops new requests and waits for running ones
    for (size_t i = 0; i < volumes.size(); i++)
        try { volumes[i]->unmount(); if (warned[i]) rc = 1; } catch (const Error& e) { rc = 1; std::cout << "Error while ejecting: " << e.what() << "\n"; }
    volumes.clear();
    std::cout << (rc ? "Finished with errors. Check the disk with First Aid on a Mac.\n" : "It is now safe to unplug the disk.\n") << std::flush;
    SetEvent(doneEvent);
    if (ownWindow) Sleep(4000);
    return rc;
}
