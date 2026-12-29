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

for codec in h264 h265 jpeg; do
  src=$tmp/video
  frames=12
  if [ "$codec" = jpeg ]; then
    src=$tmp/still
    frames=1
  fi
  "$enc" -i "$src" -o "$tmp/$codec" -w 320 -h 240 -f "nv12_$codec"
  test -s "$tmp/$codec"
  "$dec" -i "$tmp/$codec" -f "$codec" -w 320 -h 240 -t 0 -o "$tmp/$codec.sync" \
    2>"$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
  if grep -E 'Assertion .* failed|required buffer size' "$tmp/log"; then
    exit 1
  fi
  test "$(wc -c < "$tmp/$codec.sync")" -eq "$((frames * 115200))"
  if [ "$frames" -gt 1 ]; then
    "$dec" -i "$tmp/$codec" -f "$codec" -w 320 -h 240 -t 1 -o "$tmp/$codec.async"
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
