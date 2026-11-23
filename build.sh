#!/bin/sh
# Builds bin/zrawdng, the converter for Linux x86-64. It runs on the CPU only and needs AVX2 (every
# such CPU also has BMI and LZCNT). Tested with g++ 13.
# No -ffast-math or -mfma: the lossy DCT must give the same bits as the Windows build.
set -e
cd "$(dirname "$0")"
mkdir -p bin obj/cineform
# The GoPro CineForm SDK's decoder (MIT), for CineForm RAW clips. Built once; delete obj/cineform after
# changing third_party/cineform-sdk.
CF=third_party/cineform-sdk
if [ ! -f obj/cineform/done ]; then
  S=../../$CF
  CFI="-I$S/Common -I$S/Codec -I$S/ConvertLib -I$S/DecoderSDK -D_ALLOCATOR=1 -DNDEBUG -O2 -w"
  (cd obj/cineform && gcc -c $CFI $S/Codec/*.c && g++ -c $CFI $S/Codec/*.cpp $S/DecoderSDK/*.cpp $S/ConvertLib/*.cpp $S/Common/*.cpp)
  touch obj/cineform/done
fi
g++ -O3 -std=c++17 -mavx2 -mbmi -mbmi2 -mlzcnt -pthread -ffp-contract=off -static-libstdc++ -static-libgcc -Ithird_party -I$CF/Common engine/main.cpp obj/cineform/*.o -o bin/zrawdng
echo "Built bin/zrawdng"
