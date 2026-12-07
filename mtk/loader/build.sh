#!/bin/bash
# Build mtkloader.bin. MMU off means device memory: no SIMD, strict alignment, no builtins.
# Extra arguments go to the compiler (e.g. -DXNU_WDT_SECONDS=0).
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"     # the top of the tree (mtk/loader/ is two below it)

# the linker: ld.lld on the PATH, else zig's (xnu-deps/host/zig), or LLD="..." given
if [ -z "${LLD:-}" ]; then
	if command -v ld.lld >/dev/null; then LLD=ld.lld
	elif [ -x "$ROOT/xnu-deps/host/zig/zig" ]; then LLD="$ROOT/xnu-deps/host/zig/zig ld.lld"
	else echo "mtkloader: no ld.lld (on the PATH, or zig in xnu-deps/host/zig); give LLD=..." >&2; exit 1; fi
fi
[ -f "$ROOT/xnuloader/identity.h" ] || { echo "mtkloader: no xnuloader/identity.h -- xnuloader/mkidentity.sh makes it from your IPSW" >&2; exit 1; }
# -fno-stack-protector: stock clang (Arch's at least) defaults it on, and a freestanding loader has no
# __stack_chk_fail to link against. The loader has no user input, so there is no stack to protect from.
CFLAGS="--target=aarch64-linux-gnu -ffreestanding -nostdlib -fno-builtin -fno-stack-protector -mgeneral-regs-only -mstrict-align -Os -Wall -Wextra"

# The board: DEVICE=<name> includes devices/<name>/loader.h through mtk/loader/board.h, whose
# values take the place of the X6826B defaults. Without a DEVICE the loader is the X6826B's.
BOARD_CFLAGS=
if [ -n "${DEVICE:-}" ]; then
	[ -f "$ROOT/devices/$DEVICE/loader.h" ] || {
		echo "mtkloader: no $ROOT/devices/$DEVICE/loader.h (DEVICE=$DEVICE)" >&2; exit 1; }
	BOARD_CFLAGS="-DDEVICE=$DEVICE -I$ROOT/devices/$DEVICE"
	echo "mtkloader: board $DEVICE"
fi

# Two headers are made here and never kept in git (.gitignore):
#  touchfw.h   the touch controller's firmware, out of YOUR phone's hdl_firmware.img (pull-firmware.sh puts it
#              in fw-touch/): it is the vendor's, and the controller loses it at every reset, so the loader
#              carries it (tcm.h). Only a board whose touch controller is that TCM one needs it.
#  font8x16.h  the loader's 8x16 text font, rasterized on a Mac by tools/mkfont8x16.swift (from a system font,
#              which is why the bitmap is not in the repository either)
TOUCH_IMG="${TOUCH_IMG:-$ROOT/fw-touch/hdl_firmware.img}"
need_touchfw=0
if [ -z "${DEVICE:-}" ]; then
	need_touchfw=1
fi
case " $* " in
*" -DTOUCH_PROBE=1 "*|*" -DTOUCH_PROBE=1") need_touchfw=1 ;;
esac
if [ "$need_touchfw" = 1 ] && [ ! -f "$HERE/touchfw.h" ]; then
	[ -f "$TOUCH_IMG" ] || { echo "mtkloader: no $TOUCH_IMG -- run pull-firmware.sh first" >&2; exit 1; }
	python3 "$HERE/../tools/mktouchfw.py" "$TOUCH_IMG" ROMBOOT_APP_CODE "$HERE/touchfw.h"
fi
[ -f "$HERE/font8x16.h" ] || swift "$HERE/../tools/mkfont8x16.swift" > "$HERE/font8x16.h"

clang $CFLAGS $BOARD_CFLAGS "$@" -c "$HERE/start.S" -o "$HERE/start.o"
clang $CFLAGS $BOARD_CFLAGS "$@" -c "$HERE/mtkloader.c" -o "$HERE/mtkloader.o"
$LLD -T "$HERE/link.ld" --oformat binary "$HERE/start.o" "$HERE/mtkloader.o" -o "$HERE/mtkloader.bin"
ls -la "$HERE/mtkloader.bin"
