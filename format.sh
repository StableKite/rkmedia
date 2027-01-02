#!/bin/bash
##
## Copyright 2019 Fuzhou Rockchip Electronics Co., Ltd. All rights reserved.
## Use of this source code is governed by a BSD-style license that can be
## found in the LICENSE file.
##

set -eu
formatter="${CLANG_FORMAT:-clang-format-8}"
if [[ -z "${CLANG_FORMAT:-}" ]] && ! command -v "$formatter" >/dev/null; then
  formatter=clang-format
fi
command -v "$formatter" >/dev/null || {
  echo "Missing formatter: $formatter" >&2
  exit 1
}
find . -type d -name .git -prune -o -type f \
  \( -name "*.cc" -o -name "*.h" -o -name "*.hh" \) \
  -exec "$formatter" -style=llvm -i {} +
