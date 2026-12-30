#!/bin/sh
# The copies tests/repair made (build/repairTest/*_repaired*.mp4), checked by others than our own
# reader: ffprobe counts the frames the test says each has, ffmpeg decodes every one with no error,
# and AVFoundation (what QuickTime Player is built on) decodes them all (tools/checkAvFoundation.swift).
# A copy with frames missing is decoded too: the frames after a gap reference frames that are not
# there, so ffmpeg's errors are allowed in that one (noIndexGap). Run by tools/test.sh after the
# test programs; SKIP when a tool is missing.
set -u
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root" || exit 1
for tool in ffprobe ffmpeg swift; do
  command -v "$tool" >/dev/null 2>&1 || { echo "SKIP: no $tool"; exit 0; }
done
[ -f build/repairTest/noIndex_repaired.mp4 ] || { echo "FAIL: no copies in build/repairTest (tests/repair makes them)"; exit 1; }
failed=0
for pair in noIndex_repaired:90 "noIndex_repaired 2:90" noIndexEnd_repaired:35 noIndexGap_repaired:85; do
  name=${pair%:*}
  frames=${pair##*:}
  file="build/repairTest/$name.mp4"
  counted=$(ffprobe -v error -count_frames -select_streams v -show_entries stream=nb_read_frames -of csv=p=0 "$file")
  [ "$counted" = "$frames" ] || { echo "FAIL: ffprobe counts $counted frames in $name, not $frames"; failed=1; }
  errors=$(ffmpeg -v error -i "$file" -f null - 2>&1)
  case "$name" in
    noIndexGap*) ;;
    *) [ -z "$errors" ] || { echo "FAIL: ffmpeg decoding $name: $errors" | head -3; failed=1; } ;;
  esac
done
if ! perl -e 'alarm shift; exec @ARGV' 300 swift tools/checkAvFoundation.swift \
  build/repairTest/noIndex_repaired.mp4 build/repairTest/noIndexEnd_repaired.mp4 \
  > build/repairTest/avfoundation.log 2>&1; then
  grep -v 'warning' build/repairTest/avfoundation.log | grep 'FAILED\|cannot' | head -5
  echo "FAIL: AVFoundation could not decode every repaired file"; failed=1
fi
exit $failed
