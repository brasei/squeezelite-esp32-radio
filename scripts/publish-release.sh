#!/usr/bin/env bash
# Publishes a finished build as a GitHub release that the squeezelite-esp32 setup UI
# lists under "Check for updates".
#   usage: scripts/publish-release.sh <version> [notes]
#   env:   REPO = github user/repo (default: <your gh user>/squeezelite-esp32-radio)
#          SQ   = squeezelite-esp32 source tree (default: ../squeezelite-esp32)
#          TARGET = commit to tag when the tag doesn't exist yet (default: the default branch)
set -euo pipefail
cd "$(dirname "$0")/.."

VER=${1:?usage: $0 <version, e.g. 1.0.0> [notes]}
NOTES=${2:-"Retro radio firmware $VER"}
SQ=${SQ:-../squeezelite-esp32}
REPO=${REPO:-$(gh api user -q .login)/squeezelite-esp32-radio}
B=$SQ/build

for f in squeezelite.bin recovery.bin bootloader/bootloader.bin partition_table/partition-table.bin ota_data_initial.bin; do
	[ -f "$B/$f" ] || { echo "missing $B/$f - build first"; exit 1; }
done

# Full image for USB flashing. Not a .bin, because the setup UI takes the last .bin asset
# of a release as the OTA image, and that must be squeezelite.bin.
OUT=$(mktemp -d)
mkdir "$OUT/full"
cp "$B/bootloader/bootloader.bin" "$B/partition_table/partition-table.bin" \
   "$B/ota_data_initial.bin" "$B/recovery.bin" "$B/squeezelite.bin" "$OUT/full/"
cat > "$OUT/full/flash.txt" <<TXT
esptool.py -p PORT -b 460800 --chip esp32 write_flash \\
  0x1000 bootloader.bin 0x8000 partition-table.bin 0xd000 ota_data_initial.bin \\
  0x10000 recovery.bin 0x150000 squeezelite.bin
TXT
(cd "$OUT/full" && zip -q "$OUT/retro-radio-$VER-full-flash.zip" *)
cp "$B/squeezelite.bin" "$OUT/retro-radio-$VER.bin"

# The setup UI splits the release name on '#': version#idf#platform#branch.
# Version ends in -16 (the DEPTH used for the build); platform ESP32 matches the firmware.
TITLE="retro-radio-$VER-16#v4.3.5#ESP32#main"

ASSETS=("$OUT/retro-radio-$VER-full-flash.zip" "$OUT/retro-radio-$VER.bin")
if gh release view "v$VER" --repo "$REPO" >/dev/null 2>&1; then
	# made by hand on github.com ("Draft a new release"): keep its notes, fix the title
	# so the setup page can read it, and attach the images
	gh release edit "v$VER" --repo "$REPO" --title "$TITLE"
	gh release upload "v$VER" --repo "$REPO" --clobber "${ASSETS[@]}"
else
	gh release create "v$VER" --repo "$REPO" --title "$TITLE" --notes "$NOTES" ${TARGET:+--target "$TARGET"} "${ASSETS[@]}"
fi
rm -rf "$OUT"
echo "Published v$VER to https://github.com/$REPO/releases"
