#!/bin/sh
# Builds bin/zrawdng, the converter for Intel Macs (x86-64, macOS 10.15 or later). It runs on the CPU
# only and needs AVX2, which every Intel Mac from 2013 on has. Needs Apple's command line tools
# (xcode-select --install). Not yet tested on a Mac.
# No -ffast-math or -mfma: the lossy DCT must give the same bits as the Windows build.
set -e
cd "$(dirname "$0")"
mkdir -p bin obj/cineform
# The GoPro CineForm SDK's decoder (MIT), for CineForm RAW clips. Built once; delete obj/cineform after
# changing third_party/cineform-sdk.
CF=third_party/cineform-sdk
if [ ! -f obj/cineform/done ]; then
  S=../../$CF
  CFI="-arch x86_64 -mmacosx-version-min=10.15 -I$S/Common -I$S/Codec -I$S/ConvertLib -I$S/DecoderSDK -D_ALLOCATOR=1 -DNDEBUG -O2 -w"
  (cd obj/cineform && clang -c $CFI $S/Codec/*.c && clang++ -c $CFI $S/Codec/*.cpp $S/DecoderSDK/*.cpp $S/ConvertLib/*.cpp $S/Common/*.cpp)
  touch obj/cineform/done
fi
clang++ -arch x86_64 -mmacosx-version-min=10.15 -O3 -std=c++17 -mavx2 -mbmi -mbmi2 -mlzcnt -pthread -ffp-contract=off -Ithird_party -I$CF/Common engine/main.cpp obj/cineform/*.o -o bin/zrawdng
echo "Built bin/zrawdng"
