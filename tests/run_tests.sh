#!/usr/bin/env bash
# Builds and runs the AA rasterizer test suite.
# Fetches the pinned stb_truetype.h reference implementation if not present.
set -euo pipefail

cd "$(dirname "$0")"

STB_URL="https://raw.githubusercontent.com/nothings/stb/21866938dc8288aec83f31bb02e655a0d3847cd7/stb_truetype.h"
STB_SHA256="428cfe93520f2aed5e413a220b0db5bba5b17e2ebe5a64e4a8efa9eeeb67ec5f"

mkdir -p vendor
if [ ! -f vendor/stb_truetype.h ]; then
    echo "Fetching pinned stb_truetype.h ..."
    curl -sSL -o vendor/stb_truetype.h "$STB_URL"
fi

echo "$STB_SHA256  vendor/stb_truetype.h" | sha256sum -c -

SRC=../plugins/geometry_projection/source

echo "== optimized build =="
g++ -O2 -std=c++17 -Wall -Wextra \
    "$SRC/aa_rasterizer.cpp" \
    test_aa_rasterizer.cpp \
    -I "$SRC" \
    -o test_aa
./test_aa

echo "== ASan + UBSan build =="
g++ -O1 -g -std=c++17 -fsanitize=address,undefined -fno-sanitize-recover=all \
    "$SRC/aa_rasterizer.cpp" \
    test_aa_rasterizer.cpp \
    -I "$SRC" \
    -o test_aa_san
./test_aa_san

echo "ALL TEST SUITES PASSED"
