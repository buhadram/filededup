#!/usr/bin/env bash
set -euo pipefail

cmake -S . -B build --preset release
cmake --build build/ -j$(nproc) --preset release
cd build 
ctest -j"$(nproc)" --output-on-failure && sudo make install


