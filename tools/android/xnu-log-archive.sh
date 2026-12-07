#!/system/bin/sh
# Keep Android's pstore copy of the last XNU/loader log, so a run that hangs does not lose it
# when the next boot replaces the zone.
#
# Install as /data/adb/service.d/xnu-log-archive.sh (KernelSU runs it as root late in boot),
# mode 0755. Nothing here touches a partition: it copies files that pstore already created.
#
# Where the log ends up:
#   /metadata/xnu-log.txt              the newest console-ramoops, always overwritten
#   /metadata/xnu-logs/<stamp>-<name>  one file per distinct zone content
#   /data/adb/xnu-logs/...             the same, when /metadata cannot be written (SELinux)
#
# pstore on the 4.14 MediaTek kernel names the first console zone console-ramoops (not -0);
# 4.19 names it console-ramoops-0. Both are tried, plus the second console (bconsole) and the
# dump records, if this kernel ever produces them.

PSTORE=/sys/fs/pstore
PRIMARY=/metadata
FALLBACK=/data/adb/xnu-logs

# /metadata is a separate partition and may still be mounting when this starts.
i=0
while [ $i -lt 60 ]; do
	[ -d "$PRIMARY" ] && [ -w "$PRIMARY" ] && break
	i=$((i + 1))
	sleep 2
done

OUT=$PRIMARY/xnu-logs
if ! mkdir -p "$OUT" 2>/dev/null; then
	OUT=$FALLBACK
	mkdir -p "$OUT" 2>/dev/null || exit 0
fi

STAMP=$(date +%Y%m%d-%H%M%S 2>/dev/null)
[ -n "$STAMP" ] || STAMP=boot

for f in console-ramoops console-ramoops-0 console-ramoops-2 dmesg-ramoops-0 dmesg-ramoops-1; do
	[ -s "$PSTORE/$f" ] || continue
	SUM=$(sha256sum "$PSTORE/$f" 2>/dev/null | cut -d' ' -f1)
	[ -n "$SUM" ] || SUM=$STAMP
	[ -e "$OUT/.$SUM" ] && continue
	cp "$PSTORE/$f" "$OUT/$STAMP-$f.txt" 2>/dev/null || continue
	: > "$OUT/.$SUM"
	case "$f" in
	console-ramoops|console-ramoops-0)
		if [ "$OUT" = "$PRIMARY/xnu-logs" ]; then
			cp "$PSTORE/$f" "$PRIMARY/xnu-log.txt" 2>/dev/null
		fi
		;;
	esac
done
