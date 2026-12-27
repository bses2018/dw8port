#!/usr/bin/env bash
# Builds out/dw8_voice.dll, the sound converter of the DLC page's Japanese voice import
# (tools/voice/dw8_voice.c with LibAtrac9 and stb_vorbis). package.sh runs it. A source checkout
# needs a copy next to the scripts: cp out/dw8_voice.dll tools/voice/
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
source ./msys2-env.sh
src=third_party/LibAtrac9/C/src
[[ -f $src/decoder.c ]] || { echo "third_party/LibAtrac9 is missing: git submodule update --init" >&2; exit 1; }
mkdir -p out
clang -O3 -fno-math-errno -march=x86-64-v2 -shared -static -I"$src" -Ithird_party/stb -Wno-everything \
    tools/voice/dw8_voice.c "$src"/{band_extension,bit_allocation,bit_reader,decinit,decoder,huffCodes,quantization,scale_factors,tables,utility}.c \
    -o out/dw8_voice.dll
echo "Voice converter ready: out/dw8_voice.dll"
