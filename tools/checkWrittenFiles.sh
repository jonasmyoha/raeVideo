#!/bin/sh
# The files tests/writer wrote (build/writer), checked by others than our own
# reader: ffprobe accepts each and ffmpeg decodes it with no error; ffmpeg's
# decode of the MOV's PCM is the pattern tests/writer wrote, byte for byte; and
# AVFoundation (what QuickTime Player is built on) decodes every frame and
# sound sample of the files it can read (tools/checkAvFoundation.swift: not
# DNxHR or FFV1). Run by tools/test.sh after the
# test programs; SKIP when a tool is missing. Opening them in QuickTime Player
# itself stays a check by hand.
set -u
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root" || exit 1
for tool in ffprobe ffmpeg python3 swift; do
  command -v "$tool" >/dev/null 2>&1 || { echo "SKIP: no $tool"; exit 0; }
done
files=$(ls build/writer/*.mov build/writer/*.mp4 2>/dev/null)
[ -n "$files" ] || { echo "FAIL: no files in build/writer (tests/writer writes them)"; exit 1; }
failed=0
for file in $files; do
  if ! ffprobe -v error -show_entries stream=codec_name -of csv "$file" >/dev/null 2>&1; then
    echo "FAIL: ffprobe refuses $file"; failed=1
  fi
  errors=$(ffmpeg -v error -i "$file" -f null - 2>&1)
  if [ -n "$errors" ]; then
    echo "FAIL: ffmpeg decoding $file: $errors" | head -3; failed=1
  fi
done
same=$(ffmpeg -v error -i build/writer/hevcPcm.mov -map 0:a -f s16le - | python3 -I -c "
import sys
d = sys.stdin.buffer.read()
print(len(d) > 0 and d == bytes(((i * 7919 + i // 3) % 251) for i in range(len(d))))")
[ "$same" = True ] || { echo "FAIL: ffmpeg's decode of the PCM is not the pattern"; failed=1; }
# AVFoundation does not decode DNxHR or FFV1 (packages/ffmpeg's): those are left out
apple=$(echo "$files" | tr ' ' '\n' | grep -v '/dnxhr\|/ffv1')
if ! perl -e 'alarm shift; exec @ARGV' 300 swift tools/checkAvFoundation.swift $apple > build/writer/avfoundation.log 2>&1; then
  grep -v 'warning' build/writer/avfoundation.log | grep 'FAILED\|cannot' | head -5
  echo "FAIL: AVFoundation could not decode every file"; failed=1
fi
# the AAC round trip (tests/aac): its edit makes the sound exactly the 100,000
# frames encoded, for ffprobe and for AVFoundation
if [ -f build/writer/aacTone.mp4 ]; then
  duration=$(ffprobe -v error -show_entries stream=duration -of csv=p=0 build/writer/aacTone.mp4)
  [ "$duration" = "2.083333" ] || { echo "FAIL: ffprobe says the AAC lasts $duration s, not 100,000 frames"; failed=1; }
  grep -q 'aacTone.mp4: decoded: soun 100000$' build/writer/avfoundation.log || {
    echo "FAIL: AVFoundation does not decode the AAC's 100,000 frames: $(grep aacTone build/writer/avfoundation.log)"
    failed=1
  }
fi
# the 10-bit export (tests/tenBit): ffprobe reads the files at 10 bits
check_format() {
  [ -f "$1" ] || return 0
  format=$(ffprobe -v error -select_streams v:0 -show_entries stream=pix_fmt -of csv=p=0 "$1")
  [ "$format" = "$2" ] || { echo "FAIL: ffprobe says $1 is $format, not $2"; failed=1; }
}
check_format build/tenBit/hevc10.mov yuv420p10le
check_format build/tenBit/prores422_10.mov yuv422p10le
[ "$failed" -eq 0 ] && echo "ffprobe, ffmpeg and AVFoundation read every written file; the PCM is exact"
exit "$failed"
