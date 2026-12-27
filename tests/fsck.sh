#!/bin/bash
# fsck.sh <image>... : checks each image with Apple's fsck_hfs without changing it.
bad=0
for img in "$@"; do
  dev=$(hdiutil attach -nomount -readonly -noverify -imagekey diskimage-class=CRawDiskImage "$img" 2>/dev/null | awk 'NR==1{print $1}')
  part=$dev; [ -e "${dev}s1" ] && part=${dev}s1
  log=$(fsck_hfs -fn "${part/disk/rdisk}" 2>&1); rc=$?
  hdiutil detach "$dev" -quiet || hdiutil detach "$dev" -force -quiet
  if [ $rc -ne 0 ] || ! grep -q 'appears to be OK' <<<"$log"; then echo "FSCK FAILED $img (exit $rc)"; echo "$log" | tail -15; bad=1; fi
done
exit $bad
