#!/bin/sh
# Exercise the MPP example programs using a changing two-tone NV12 pattern.
set -eu
export LC_ALL=C
enc=$1
dec=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Keep the fixture small enough for a board with a RAM-backed /tmp.
awk 'BEGIN {
  for (i = 0; i < 160; ++i) {
    dark = dark sprintf("%c", 48)
    light = light sprintf("%c", 208)
    neutral = neutral sprintf("%c", 128)
  }
  for (i = 0; i < 12; ++i) {
    row = (i % 2 == 0) ? dark light : light dark
    for (j = 0; j < 240; ++j) printf "%s", row
    for (j = 0; j < 120; ++j) printf "%s%s", neutral, neutral
  }
}' > "$tmp/video"
head -c 115200 "$tmp/video" > "$tmp/still"

check_log() {
  if grep -E 'Assertion .* failed|required buffer size|cleaning leaked buffer|put_pool .*found [1-9][0-9]* used' "$tmp/log"; then
    cat "$tmp/log" >&2
    exit 1
  fi
}

run() {
  "$@" >"$tmp/log" 2>&1 || { cat "$tmp/log" >&2; exit 1; }
  check_log
}

reject() {
  status=0
  "$@" >"$tmp/log" 2>&1 || status=$?
  if [ "$status" -ne 1 ]; then
    cat "$tmp/log" >&2
    echo "Expected failure, got $status from $*" >&2
    exit 1
  fi
  check_log
  cmp "$tmp/expected" "$tmp/previous"
  for partial in "$tmp/previous".*; do test ! -e "$partial"; done
}

printf 'existing output\n' >"$tmp/expected"
cp "$tmp/expected" "$tmp/previous"
head -c 230399 "$tmp/video" >"$tmp/short"
: >"$tmp/empty"
reject "$enc" -i "$tmp/short" -o "$tmp/previous" -w 320 -h 240 -f nv12_h264
reject "$enc" -i "$tmp/still" -o "$tmp/previous" -w 320x -h 240 -f nv12_h264
reject "$enc" -i "$tmp/still" -o "$tmp/previous" -w 319 -h 240 -f nv12_h264
reject "$enc" -i "$tmp/still" -o "$tmp/still" -w 320 -h 240 -f nv12_h264
head -c 115200 "$tmp/video" | cmp - "$tmp/still"
reject "$dec" -i "$tmp/empty" -f h264 -t 1 -o "$tmp/previous"
reject "$dec" -i "$tmp/empty" -f jpeg -w 320 -h 240 -o "$tmp/previous"
reject "$dec" -i "$tmp/empty" -f h265 -t 1x -o "$tmp/previous"

for codec in h264 h265 jpeg; do
  src=$tmp/video
  frames=12
  if [ "$codec" = jpeg ]; then
    src=$tmp/still
    frames=1
  fi
  run "$enc" -i "$src" -o "$tmp/$codec" -w 320 -h 240 -f "nv12_$codec"
  test -s "$tmp/$codec"
  run "$dec" -i "$tmp/$codec" -f "$codec" -w 320 -h 240 -t 0 -o "$tmp/$codec.sync"
  test "$(wc -c < "$tmp/$codec.sync")" -eq "$((frames * 115200))"
  if [ "$frames" -gt 1 ]; then
    run "$dec" -i "$tmp/$codec" -f "$codec" -w 320 -h 240 -t 1 -o "$tmp/$codec.async"
    cmp "$tmp/$codec.sync" "$tmp/$codec.async"
  fi
  # Check both halves of every frame, allowing for lossy compression.
  i=0
  while [ "$i" -lt "$frames" ]; do
    pos=$((i * 115200 + 120 * 320))
    dark=$((pos + 80 + (i % 2) * 160))
    light=$((pos + 240 - (i % 2) * 160))
    test "$(od -An -tu1 -j "$dark" -N 1 "$tmp/$codec.sync")" -lt 80
    test "$(od -An -tu1 -j "$light" -N 1 "$tmp/$codec.sync")" -gt 176
    i=$((i + 1))
  done
  echo "$codec passed ($frames frames)"
done

head -c "$(($(wc -c < "$tmp/jpeg") - 2))" "$tmp/jpeg" > "$tmp/no-eoi"
reject "$dec" -i "$tmp/no-eoi" -f jpeg -w 320 -h 240 -o "$tmp/previous"
mkdir "$tmp/parts"
run "$enc" -i "$tmp/still" -o "$tmp/idr" -w 320 -h 240 -f nv12_h264
i=0
while [ "$i" -lt 12 ]; do
  cp "$tmp/idr" "$tmp/parts/$i.h264_frame"
  i=$((i + 1))
done
reject "$dec" -d "$tmp/parts" -f h264 -o "$tmp/parts/1.h264_frame"
cmp "$tmp/idr" "$tmp/parts/1.h264_frame"
for async in 0 1; do
  run "$dec" -d "$tmp/parts" -f h264 -t "$async" -o "$tmp/dir.$async"
  test "$(wc -c < "$tmp/dir.$async")" -eq "$((12 * 115200))"
done
cmp "$tmp/dir.0" "$tmp/dir.1"
echo "12 packets in directory, sync/async and 9 negative cases passed"
