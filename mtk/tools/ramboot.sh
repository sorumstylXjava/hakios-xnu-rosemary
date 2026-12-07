#!/bin/bash
# Boot one boot image from RAM on a MediaTek HakiOS phone, writing nothing at all:
#
#   HAKIOS_SERIAL=<serial> mtk/tools/ramboot.sh [boot.img]
#
# This is the first test for a new device (AGENTS.md §4, stage 7): fastboot loads the image into
# DRAM and starts it; no partition (boot_a, boot_b, preloader, userdata, ...) is written, so a
# bad image costs a power cycle and nothing else. The image is the one `make boot-image` makes
# (mtk/loader/build_flashed.py: mtkloader, the phone's own Android kernel, and the XNU payload).
#
# The default image is xnu-flashed-slot_a.img. BOOT_IMAGE= names another. For rosemary the chain
# base is the installed Evolution X boot_a (backup/boot_a_current.img, header v2/page 2048 verified,
# AGENTS.md §7.9):
#
#   make boot-image DEVICE=rosemary ANDROID_BOOT=$PWD/backup/boot_a_current.img RAMDISK=userland/hello
#
# After Android comes back, the loader's log is in /sys/fs/pstore/console-ramoops (4.14 kernel):
#
#   adb shell su -c 'cat /sys/fs/pstore/console-ramoops'
#
# STATUS ON ROSEMARY (2026-12-06): this unit does NOT start an image this way. `fastboot boot`
# reports "Sending ... OKAY" and then "Booting FAILED (usb_read failed: No such device)"; the
# phone drops USB and comes back to Android. console-ramoops had no loader lines at all, so the
# loader never ran. A control test with a plain stock boot.img stalled mid-transfer and wedged the
# endpoint. No partition was written. See AGENTS.md §11. Because of that this script refuses to
# run unless RAMBOOT_TRY_ANYWAY=1; set it only when there is a new reason (a different phone/LK, or
# a fix already proven elsewhere), not to "try again".
#
# It still applies to MediaTek phones whose LK accepts `fastboot boot`.
set -e
S=${HAKIOS_SERIAL:?set HAKIOS_SERIAL to the serial of your phone, as adb devices shows it}
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
IMAGE=${BOOT_IMAGE:-$1}
[ -n "$IMAGE" ] || IMAGE="$ROOT/xnu-flashed-slot_a.img"

[ -f "$IMAGE" ] || { echo "ramboot: no $IMAGE -- make boot-image DEVICE=<device> ANDROID_BOOT=<stock boot.img> first" >&2; exit 1; }
[ -s "$IMAGE" ] || { echo "ramboot: $IMAGE is empty" >&2; exit 1; }

if [ "${RAMBOOT_TRY_ANYWAY:-0}" != 1 ]; then
	cat >&2 <<'EOF'
ramboot: not starting: on rosemary this path is already known to fail.
  fastboot boot sent the image, then reported "Booting FAILED (usb_read failed: No such
  device)"; the phone dropped USB, came back to Android, and console-ramoops had no
  mtkloader/XNU lines. A stock boot.img control test stalled mid-transfer instead.
  No partition was written. See AGENTS.md §11.
  Use another path (inactive slot, BROM/mtkclient, or boot_a with explicit approval), or set
  RAMBOOT_TRY_ANYWAY=1 only if you have a new reason to expect a different result.
EOF
	exit 2
fi

# adb to the bootloader is the safe way to reach fastboot (no key combo, no timing).
if [ "$(adb -s "$S" get-state 2>/dev/null)" = device ]; then
	adb -s "$S" reboot bootloader
fi
for i in $(seq 1 120); do
	fastboot devices | grep -q "$S" && break
	sleep 1
done
fastboot devices | grep -q "$S" || { echo "ramboot: the phone did not come up in fastboot" >&2; exit 1; }

echo "ramboot: booting $IMAGE from RAM; nothing is written"
if ! fastboot -s "$S" boot "$IMAGE"; then
	echo "ramboot: fastboot refused or lost the phone while booting from RAM." >&2
	echo "ramboot: measured on rosemary 2026-12-06: 'Booting FAILED (usb_read failed: No such" >&2
	echo "ramboot: device)', then the phone returned to Android; console-ramoops had no loader" >&2
	echo "ramboot: output. This path does not work on this unit." >&2
	echo "ramboot: do not flash anything to work around it. The alternatives are an inactive-slot" >&2
	echo "ramboot: trial, BROM/mtkclient, or flashing boot_a with explicit owner approval and a" >&2
	echo "ramboot: rehearsed recovery (AGENTS.md §11, §12)." >&2
	exit 1
fi
echo "ramboot: image started. The phone runs it from DRAM; a power cycle returns to Android."
