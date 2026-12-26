#!/bin/sh
# Build macOS VST3 senza Xcode.app (solo Command Line Tools + CMake).
# Output: <questa-cartella>/build/NAM On Steroids.vst3
clear
set -e
cd "$(dirname "$0")"
rm -rf build
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="x86_64;arm64"
cmake --build build --config Release -j 8
codesign --force -s - "build/NAM On Steroids.vst3"
echo "OK: build/NAM On Steroids.vst3"
