#!/usr/bin/env bash
set -euo pipefail

cmake -S . -B build --preset release
cmake --build build/ -j$(nproc) --preset release
cd build 
make test && sudo make install


