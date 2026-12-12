#!/bin/bash
# Keep the QNX VM's disk descriptor healthy.
#
# mkqnximage writes a VMDK descriptor with no "CID=" line. Each time QEMU opens
# it, QEMU adds one "parentCID=" line, and the file is capped at 512 bytes. After
# about 19 boots the last line (the one pointing at the real disk) is cut off,
# and QNX boots with "Can't mount /system ... Invalid argument".
# This rewrites a clean descriptor (with a CID line, so it no longer grows)
# before every boot. The disk data itself (output/disk-qemu) is not touched.
d="${1:-$HOME/qnxvm/output}"
raw="$d/disk-qemu"
[ -f "$raw" ] || exit 0
sectors=$(( $(stat -c %s "$raw") / 512 ))
{
  printf '# Disk DescriptorFile\nversion=1\nCID=fffffffe\nparentCID=ffffffff\ncreateType="monolithicFlat"\n\n'
  printf '# Extent description\nRW %d FLAT "disk-qemu" 0\n\n' "$sectors"
  printf '# The Disk Data Base\n#DDB\nddb.adapterType = "ide"\n'
} > "$d/disk-qemu.vmdk"
