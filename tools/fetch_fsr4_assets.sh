#!/usr/bin/env bash
# Downloads the FSR 4 v07 INT8/DOT4 asset set (SPIR-V passes, model initializers, pre-pass
# weights) used by the FSR-Vulkan provider into fsr4_shaders/. Output 1920x1080 needs the 1080
# tier, 1440p and 2160p outputs (menu: output resolution) the 2160 tier; UC_FSR4_TIERS selects them.
#
# WHERE THESE FILES COME FROM - read before running:
#   - They are NOT downloaded from AMD and are NOT distributed or endorsed by AMD.
#   - They come from FireBurn's Q2RTX repository (github.com/FireBurn/Q2RTX, pinned commit below),
#     whose author built them from FSR 4 source code that AMD briefly published under the MIT
#     license (see LICENSE-FSR4-v07.txt in the download).
#   - They are not part of this repository and this port does not ship them. Running this script
#     is your own choice; the port works without them (FSR 3.1, DLSS, TAA, native).
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
echo "Fetching FSR 4 assets from FireBurn's Q2RTX repository (third party; not from AMD)."
commit=ae8d628fae208813172446d1e49ed94150b04658
base="https://raw.githubusercontent.com/FireBurn/Q2RTX/$commit/baseq2/fsr4_shaders"
dest=fsr4_shaders
mkdir -p "$dest"
files=(LICENSE-FSR4-v07.txt rcas.spv spd_auto_exposure.spv)
for model in native quality balanced performance ultraperf drs; do
    files+=("fsr4_model_v07_i8_${model}_initializers.bin"
            "fsr4_model_v07_i8_${model}_pre_weights.bin"
            "fsr4_model_v07_i8_${model}_shader_manifest.json")
    for tier in ${UC_FSR4_TIERS:-1080 2160}; do
        files+=("fsr4_model_v07_i8_${model}_${tier}_pre.spv"
                "fsr4_model_v07_i8_${model}_${tier}_post.spv")
        for pass in $(seq 1 12); do
            files+=("fsr4_model_v07_i8_${model}_${tier}_pass${pass}.spv")
        done
    done
done
fetched=0
for file in "${files[@]}"; do
    if [[ -s $dest/$file ]]; then continue; fi
    curl -fsSL --retry 3 -o "$dest/$file.part" "$base/$file"
    mv "$dest/$file.part" "$dest/$file"
    fetched=$((fetched + 1))
done
echo "FSR 4 assets: ${#files[@]} files in $PWD/$dest ($fetched downloaded)"
# Faster, bit-exact post passes (fsr4_shaders/opt), when spirv-cross and glslang are available.
if command -v spirv-cross >/dev/null && command -v glslangValidator >/dev/null; then
    bash tools/fsr4_optimize.sh
fi
