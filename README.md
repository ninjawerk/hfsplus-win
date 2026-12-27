# HFS+ for Windows

Read and write Mac OS Extended (HFS+) disks on Windows, including case-sensitive and journaled ones. The disk appears as a normal drive letter.

> **This is new software that writes to your disk. Keep a backup of anything you cannot lose**, and start with `--read-only`.

## Using it

1. Install [WinFsp](https://winfsp.dev/rel/), the signed driver that lets ordinary programs provide drives.
2. Get `hfsplus.exe`: open the latest successful run under [Actions](../../actions), and download `hfsplus-x64` (or `hfsplus-ARM64`). You need to be signed in to GitHub.
3. Plug in the disk. **If Windows offers to format it, choose Cancel.** Formatting erases the disk.
4. Run `hfsplus.exe` and accept the administrator prompt, which raw disk access needs. Windows may warn that the program is unsigned.
5. When you are finished, press Enter in its window and wait for "It is now safe to unplug the disk."

| Option | Effect |
|---|---|
| `--list` | Show HFS+ volumes and quit. Changes nothing. |
| `--read-only` | Never write to the disk. |
| `--drive X` | Use this drive letter. |
| `--disk N` | Use only physical disk N. |
| `--image FILE` | Open a disk image instead. |

## What to expect

| | |
|---|---|
| Files and folders | Read, create, change, rename, delete |
| Unplugging without ejecting | The disk stays consistent; the last few seconds of changes can be lost |
| Names differing only in case | Windows cannot tell these apart, so the second is shown as `name~123.txt` |
| Characters Windows forbids | Shown as substitutes and stored correctly |
| Symbolic links | Followed; cannot be created |
| Hard links | Read and write; cannot be renamed or deleted |
| Resource forks, extended attributes | Not shown; kept when a file is changed, moved or renamed on the same disk |
| Files with Apple's transparent compression | Listed, but cannot be opened |
| APFS, encrypted volumes, Time Machine folder links | Not supported |
| Windows permissions | Accepted and ignored; everyone on the PC can use the drive |

A disk is mounted read-only if it was left damaged, is locked, or was not ejected cleanly and has no journal. Run First Aid in Disk Utility on a Mac in that case.

## How it stays safe

- Nothing is written until something actually changes.
- Every metadata change goes through the HFS+ journal, so an interrupted write is completed or discarded as a whole, here or on a Mac.
- A failed operation is rolled back in memory. A failed disk write stops all further writing.
- Before each save it checks that no other computer changed the disk in the meantime, for example while the PC slept.

## How it is tested

Each push runs this on GitHub:

1. **macOS:** random operations are checked against a model, against Apple's `fsck_hfs`, and by mounting the result on macOS. Power loss is simulated at random moments, with recovery done both by this driver and by macOS. Metadata is also damaged at random to look for crashes.
2. **Windows:** a Mac-made volume (`tests/fixture.img.gz`, from `make_image.sh` and `mac_fixture.sh`) is mounted as an image and as an attached disk, then used with normal programs, robocopy, git and many threads.
3. **macOS again:** `fsck_hfs` and a full comparison check what Windows wrote.

Run the macOS part yourself; it only touches images it creates:

    cmake -S . -B build -DSANITIZE=ON && cmake --build build -j8
    tests/run_mac.sh build

## Building on Windows

Install Visual Studio with C++, CMake, and WinFsp with its "Developer" files, then:

    cmake -S . -B build -A x64
    cmake --build build --config Release

## Layout

`src/core` is the file system and has no Windows code. `src/win` connects it to WinFsp and raw disks. `src/tool` is a small command-line tool for images.

## Licence and credits

[MIT](LICENSE). Uses WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos: https://github.com/winfsp/winfsp

The disk format follows Apple's published HFS+ documentation and headers. Mac OS Extended and HFS+ are Apple technologies; this project is not affiliated with Apple.
