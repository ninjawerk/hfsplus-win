#!/bin/bash
# make_image.sh <file> <sectors> <mbr|raw> [newfs_hfs options...]
# Creates an empty HFS+ image with Apple's own newfs_hfs. Only ever touches the image it creates.
set -euo pipefail
out=$1 sectors=$2 layout=$3; shift 3
[ ! -e "$out" ] || { echo "$out already exists" >&2; exit 1; }
python3 -I - "$out" "$sectors" "$layout" <<'P'
import struct, sys
out, sectors, layout = sys.argv[1], int(sys.argv[2]), sys.argv[3]
with open(out, 'wb') as f:
    total = (sectors + (2048 if layout == 'mbr' else 0)) * 512
    # Whole megabytes, as virtual disks on Windows need. The partition itself may be any size.
    f.truncate(total if layout == 'raw' else (total + 0xFFFFF) // 0x100000 * 0x100000)
    if layout == 'mbr':
        f.seek(446)
        f.write(struct.pack('<B3sB3sII', 0, b'\xfe\xff\xff', 0xAF, b'\xfe\xff\xff', 2048, sectors))
        f.seek(510)
        f.write(b'\x55\xaa')
P
dev=$(hdiutil attach -nomount -noverify -imagekey diskimage-class=CRawDiskImage "$out" 2>/dev/null | awk 'NR==1{print $1}')
case "$dev" in /dev/disk[0-9]*) ;; *) echo "attach failed" >&2; exit 1;; esac
trap 'hdiutil detach "$dev" -quiet || hdiutil detach "$dev" -force -quiet' EXIT
# Refuse to format anything that is not a disk image.
diskutil info "$dev" | grep -q 'Disk Image' || { echo "$dev is not a disk image" >&2; exit 1; }
part=$dev; [ "$layout" = raw ] || part=${dev}s1
newfs_hfs "$@" "${part/disk/rdisk}" >/dev/null 2>&1
# The first mount on a Mac sets up the journal.
mnt=$(mktemp -d)
hdiutil detach "$dev" -quiet; trap - EXIT
hdiutil attach -nobrowse -noverify -mountpoint "$mnt" -imagekey diskimage-class=CRawDiskImage "$out" >/dev/null 2>&1
touch "$mnt/.metadata_never_index"
hdiutil detach "$mnt" -quiet || { sleep 1; hdiutil detach "$mnt" -force -quiet; }
rmdir "$mnt"
