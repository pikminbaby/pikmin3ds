#!/bin/bash
# Builds pikmin3ds.cia (the HOME Menu version) after the normal build and puts it on the SD card in /cias.
# Runs from "make" (see the Makefile). Never fails the build: if anything here goes wrong it only says so.
# The two tools it needs are downloaded once into C:\work3ds\tools:
#   makerom    - https://github.com/3DSGuy/Project_CTR (makerom v0.19.0)
#   bannertool - https://github.com/diasurgical/bannertool (1.2.0)
# Pikmin 3DS port - published by @ungernsternberglover
cd "$(dirname "$0")/../.." || exit 0
ROOT="$(pwd)"
TOOLS="$ROOT/../tools"
mkdir -p "$TOOLS"

# everything this script says also goes to Desktop\pikmin_logs\cia_log.txt (sent along with the game's logs)
LOGDIR="$(cygpath -D 2>/dev/null)/pikmin_logs"
[ -n "$(cygpath -D 2>/dev/null)" ] || LOGDIR="$ROOT"
mkdir -p "$LOGDIR" 2>/dev/null
LOG="$LOGDIR/cia_log.txt"
echo "[cia] $(date) build $(grep -o 'build M[0-9a-z]*' "$ROOT/ctr_port/ctr_main.cpp" | head -1)" > "$LOG" 2>/dev/null
say() { echo "[cia] $*"; echo "[cia] $*" >> "$LOG" 2>/dev/null; }

pick() { for c in "$@"; do [ -x "$c" ] && { echo "$c"; return 0; }; command -v "$c" 2>/dev/null && return 0; done; return 1; }
CURL=$(pick /c/Windows/System32/curl.exe curl)
TAR=$(pick /c/Windows/System32/tar.exe)

fetch() { # url, zip name, folder
	local url="$1" zip="$TOOLS/$2" dir="$TOOLS/$3"
	[ -d "$dir" ] && return 0
	[ -n "$CURL" ] || { say "no curl to download $2"; return 1; }
	say "downloading $2 (one time only)..."
	"$CURL" -L --fail --silent --show-error --max-time 180 -o "$zip" "$url" || { say "download failed: $url"; rm -f "$zip"; return 1; }
	mkdir -p "$dir"
	if [ -n "$TAR" ]; then
		( cd "$dir" && "$TAR" -xf "$(cygpath -w "$zip" 2>/dev/null || echo "$zip")" ) || { say "could not unpack $2"; rm -rf "$dir"; return 1; }
	elif command -v unzip >/dev/null; then
		unzip -q -o "$zip" -d "$dir" || { say "could not unpack $2"; rm -rf "$dir"; return 1; }
	else
		say "nothing to unpack $2 with"; rm -rf "$dir"; return 1
	fi
	rm -f "$zip"
}

fetch https://github.com/3DSGuy/Project_CTR/releases/download/makerom-v0.19.0/makerom-v0.19.0-win_x86_64.zip makerom.zip makerom || exit 0
fetch https://github.com/diasurgical/bannertool/releases/download/1.2.0/bannertool.zip bannertool.zip bannertool || exit 0

MAKEROM=$(ls "$TOOLS"/makerom/makerom.exe "$TOOLS"/makerom/*/makerom.exe 2>/dev/null | head -1)
BANNERTOOL=$(ls "$TOOLS"/bannertool/windows-x86_64/bannertool.exe 2>/dev/null | head -1)
[ -n "$MAKEROM" ] && [ -n "$BANNERTOOL" ] || { say "tools missing after download (makerom='$MAKEROM' bannertool='$BANNERTOOL')"; exit 0; }

say "building pikmin3ds.cia ..."
# an old CIA must never be passed on as the new one: remove it first, here and on the SD card if this one fails
rm -f "$ROOT/pikmin3ds.cia"
if ! make --no-print-directory cia MAKEROM="$MAKEROM" BANNERTOOL="$BANNERTOOL" >> "$LOG" 2>&1 || [ ! -f "$ROOT/pikmin3ds.cia" ]; then
	tail -n 15 "$LOG"
	say "the CIA could not be built this time (the normal .3dsx is fine; use the Homebrew Launcher)"
	for d in /d /e /f /g /h /i /j /k /l /m /n /o /p /q /r /s /t /u /v /w /x /y /z; do
		[ -f "$d/cias/pikmin3ds.cia" ] && rm -f "$d/cias/pikmin3ds.cia" && say "removed the old pikmin3ds.cia from $d/cias"
	done
	exit 0
fi
say "pikmin3ds.cia built ($(stat -c %s "$ROOT/pikmin3ds.cia" 2>/dev/null) bytes)"

# put it on the SD card (any drive other than C: with a 3ds folder)
for d in /d /e /f /g /h /i /j /k /l /m /n /o /p /q /r /s /t /u /v /w /x /y /z; do
	if [ -d "$d/3ds" ]; then
		mkdir -p "$d/cias" && cp -f "$ROOT/pikmin3ds.cia" "$d/cias/pikmin3ds.cia" && \
			say "pikmin3ds.cia copied to the SD card ($d/cias). Install it once with FBI: SD > cias > pikmin3ds.cia > Install and delete CIA."
		exit 0
	fi
done
cp -f "$ROOT/pikmin3ds.cia" "$(cygpath -D 2>/dev/null || echo "$ROOT")/" 2>/dev/null && say "no SD card found: pikmin3ds.cia is on your Desktop"
exit 0
