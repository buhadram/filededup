cmake -S . -B build --preset release
cmake --build build/ -j$(nproc) --preset release
