#!/bin/bash
# Runs the real build and keeps a copy of everything it prints in Desktop\pikmin_logs\build_log.txt, so a failed build
# can be sent along with the game's logs. Exits with the build's own result.
# Pikmin 3DS port - published by @ungernsternberglover
MAKECMD="$1"; TOP="$2"
DESK="$(cygpath -D 2>/dev/null)"
LOGDIR="${DESK:-$TOP}/pikmin_logs"
mkdir -p "$LOGDIR" 2>/dev/null
LOG="$LOGDIR/build_log.txt"
echo "build $(grep -o 'build M[0-9a-z]*' "$TOP/ctr_port/ctr_main.cpp" | head -1), $(date)" > "$LOG" 2>/dev/null
"$MAKECMD" --no-print-directory -C "$TOP/build" -f "$TOP/Makefile" 2>&1 | tee -a "$LOG"
rc=${PIPESTATUS[0]}
if [ "$rc" -ne 0 ]; then
	echo "BUILD FAILED (send Desktop\\pikmin_logs\\build_log.txt to Claude)" | tee -a "$LOG"
else
	echo "build OK: $(ls -l "$TOP/pikmin3ds.3dsx" 2>/dev/null)" | tee -a "$LOG"
fi
exit $rc
