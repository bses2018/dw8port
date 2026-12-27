#!/usr/bin/env bash
# Builds the Windows release: dist/dw8port-windows/ and dist/dw8port-windows-<version>.zip.
# Run after `bash build.sh` (and, for DLSS, `bash packaging/windows/build_dlss.sh`).
#
#   dw8port-windows/
#     DW8Launcher.exe                 the launcher (settings, mods, saves, Install DLSS, PLAY)
#     Play Dynasty Warriors 8.exe     starts the game with the saved settings (for Steam/shortcuts)
#     bin/DynastyWarriors8.exe        the port, with the MSYS2 CLANG64 DLLs it loads
#     bin/ucport_dlss.dll             the DLSS bridge (only if it was built; MIT + NVIDIA NGX code)
#     scripts/*.py                    converts the player's eboot.bin at the first start (Python 3)
#     python/                         python.org's embeddable Python, unmodified (runs scripts/ and tools/)
#     pylibs/                         numpy, Pillow and ncnn, the official PyPI wheels unpacked unmodified
#                                     (for tools/graphics_tab.py: the native menu entries' pictures)
#     tools/*.py                      the tools the launcher runs before a start (Python 3, standard
#                                     library; graphics_tab.py also pylibs/), the save-backup tool and
#                                     the glyph tools; the developer and research tools stay in the
#                                     source repository
#     shaders/recipe.zip, launcher/dw8.png, licenses/, README.md, README-Windows.txt, LICENSE
#
# Never packaged: game files, NVIDIA's DLSS runtime (nvngx_*.dll: the launcher downloads it from
# NVIDIA after the player accepts NVIDIA's license), FSR 4 assets, HD textures and the upscaler
# that makes them (the 4x-UltraSharp model and its ncnn program: downloaded by tools/dw8_hd_textures.py on the
# player's PC after they agree; the textures are made there from the player's game files).
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
source ./msys2-env.sh
version=${1:-${DW8_VERSION:-$(sed -n 's/^FILEVERSION \([0-9]*\),\([0-9]*\),\([0-9]*\),.*/\1.\2.\3/p' packaging/windows/dw8.rc)}}   # package.sh [version]
for f in DynastyWarriors8.exe DW8Launcher.exe dw8-play.exe dw8-gpu-capabilities.exe; do
    [[ -f out/$f ]] || { echo "out/$f is missing: run bash build.sh first" >&2; exit 1; }
done

name=dw8port-windows
dest=out/stage/$name
rm -rf -- out/stage
mkdir -p "$dest/bin" "$dest/tools" "$dest/shaders" "$dest/launcher" "$dest/licenses"

# Executables without debug information (out/ keeps the symbols for crash reports).
llvm-strip --strip-debug -o "$dest/DW8Launcher.exe" out/DW8Launcher.exe
llvm-strip --strip-debug -o "$dest/Play Dynasty Warriors 8.exe" out/dw8-play.exe
for exe in DynastyWarriors8.exe dw8-gpu-capabilities.exe; do
    llvm-strip --strip-debug -o "$dest/bin/$exe" "out/$exe"
done
# Every DLL the game loads from the CLANG64 tree (SDL3, FFmpeg, Vulkan loader, ...).
ldd "$dest/bin/DynastyWarriors8.exe" "$dest/bin/dw8-gpu-capabilities.exe" |
    awk '/\/clang64\/bin\// {print $3}' | sort -u | while read -r dll; do
        cp -u "$dll" "$dest/bin/"
    done

# The DLSS bridge: our MIT code with NVIDIA's NGX SDK object code linked in (allowed by the
# NVIDIA RTX SDKs License as part of an application; its notice goes along). NVIDIA's runtime
# DLLs are not packaged.
if [[ -f out/ucport_dlss.dll ]]; then
    cp out/ucport_dlss.dll "$dest/bin/"
    sdk=${DLSS_SDK_ROOT:-refs/DLSS}
    [[ -f $sdk/LICENSE.txt ]] || { echo "NVIDIA's license is needed next to the bridge: no $sdk/LICENSE.txt" >&2; exit 1; }
    cp "$sdk/LICENSE.txt" "$dest/licenses/NVIDIA-RTX-SDKs-LICENSE.txt"
    cp gpu/dlss_bridge/LICENSE.txt "$dest/licenses/ucport_dlss-bridge-LICENSE.txt"
else
    echo "Note: out/ucport_dlss.dll not built (packaging/windows/build_dlss.sh): the package has no DLSS." >&2
fi
rm -f "$dest"/bin/nvngx_*.dll

# What the launcher runs at a start (and what those tools import), plus the player tools the
# readmes name. A listed file that is missing stops the package.
player_tools=(
    dw8_patches disasm dw8_ultrawide dw8_native_menu                # the game patch file
    graphics_tab dw8_game_textures                                  # native menu entries: text, pictures
    dw8_gcn_shaders dw8_shader_recipe                               # the shader prebuild
    dw8_achievements                                                # trophies -> achievements
    dw8_dlss                                                        # Install DLSS from NVIDIA
    dw8_mods linkdata_mod                                           # the MODS tab
    dw8_dlc                                                         # the DLC tab (with tools/dlc/)
    dw8_save_backup dw8_pc_save                                     # restore save backups; import Steam saves
    dw8_hd_textures make_hd make_arrow_hd                           # Build HD textures (launcher)
    make_glyphs make_pads                                           # Xbox / Switch button glyphs
)
for tool in "${player_tools[@]}"; do cp "tools/$tool.py" "$dest/tools/"; done
# Build HD textures: which textures to make and where they are in the game files (keys and
# places only, no pictures). The upscaler itself (the 4x-UltraSharp model and its ncnn program) is never
# packaged: tools/dw8_hd_textures.py downloads it on the player's PC after they agree.
cp tools/dw8_hd_recipe.json "$dest/tools/"
# The DLC tab's outfit converter: our code and the two networks' weights (learned numbers, no
# pictures or models of the game); it works on the player's own Steam and PS4 files. texconv is
# Microsoft's DirectXTex release (MIT, signed by Microsoft), pinned and downloaded once.
mkdir -p "$dest/tools/dlc"
cp tools/dlc/*.py tools/dlc/base_costumes.json tools/dlc/outfit_{maps,normals}.{param,bin} "$dest/tools/dlc/"
# The DLC page's Japanese voice import: our converter, built here from tools/voice/dw8_voice.c.
bash packaging/windows/build_voice.sh
mkdir -p "$dest/tools/voice"
cp tools/voice/*.py out/dw8_voice.dll "$dest/tools/voice/"
cp third_party/LibAtrac9/LICENSE "$dest/licenses/LibAtrac9-LICENSE.txt"
sed -n '/^This software is available under 2 licenses/,/^\*\//p' third_party/stb/stb_vorbis.c > "$dest/licenses/stb_vorbis-LICENSE.txt"
grep -q 'Copyright (c) 2017 Sean Barrett' "$dest/licenses/stb_vorbis-LICENSE.txt"
texconv_sha256=dcfdec10244e02cf5037fba089c55fb7e1326b1c8181742d77d15fa5cb5eef06   # DirectXTex may2026
mkdir -p refs/directxtex
if [[ ! -f refs/directxtex/texconv.exe ]]; then
    curl -fsSL -o refs/directxtex/texconv.exe.part https://github.com/microsoft/DirectXTex/releases/download/may2026/texconv.exe
    mv refs/directxtex/texconv.exe.part refs/directxtex/texconv.exe
fi
echo "$texconv_sha256 *refs/directxtex/texconv.exe" | sha256sum -c --quiet - ||
    { echo "refs/directxtex/texconv.exe does not match its pinned SHA-256: delete it and run again" >&2; exit 1; }
cp refs/directxtex/texconv.exe "$dest/tools/dlc/"
# Python for those tools: python.org's embeddable package (PSF license), shipped unmodified in
# python/ so its files can be checked against python.org; the launcher uses it first. The zip
# is downloaded once into refs/python and must match python.org's published SHA-256, and every
# program file in it must carry a valid Python Software Foundation or Microsoft signature.
py_version=3.15.2
py_zip=python-$py_version-embed-amd64.zip
py_sha256=d012f3aa29cf07436dae8aea1fec0fd195c2612a0b059b1f915ae0afb9ad1f62   # python.org, 2026-10-25
mkdir -p refs/python
if [[ ! -f refs/python/$py_zip ]]; then
    curl -fsSL -o "refs/python/$py_zip.part" "https://www.python.org/ftp/python/$py_version/$py_zip"
    mv "refs/python/$py_zip.part" "refs/python/$py_zip"
fi
echo "$py_sha256 *refs/python/$py_zip" | sha256sum -c --quiet - ||
    { echo "refs/python/$py_zip does not match python.org's SHA-256: delete it and run again" >&2; exit 1; }
mkdir -p "$dest/python"
unzip -q "refs/python/$py_zip" -d "$dest/python"
unsigned=$(powershell.exe -NoProfile -Command "Get-ChildItem '$(cygpath -w "$dest/python")' -Include *.exe,*.dll,*.pyd -Recurse |
    Where-Object { \$s = Get-AuthenticodeSignature \$_.FullName; \$s.Status -ne 'Valid' -or
        \$s.SignerCertificate.Subject -notmatch 'CN=(Python Software Foundation|Microsoft Windows|Microsoft Corporation),' } |
    ForEach-Object { \$_.Name }" | tr -d '\r')
[[ -z $unsigned ]] || { echo "Python files without a valid PSF/Microsoft signature: $unsigned" >&2; exit 1; }
cp "$dest/python/LICENSE.txt" "$dest/licenses/Python-LICENSE.txt"

# numpy and Pillow for tools/graphics_tab.py (the native menu entries' pictures): the official
# wheels from PyPI for that Python, pinned by SHA-256 like `pip install --require-hashes`,
# downloaded once into refs/wheels and unpacked unmodified into pylibs/ (python/ stays as
# python.org ships it; graphics_tab.py puts pylibs/ on its own path). Their program files are
# not Authenticode-signed (but for Microsoft's msvcp140 in numpy.libs): the pinned wheel hashes (the ones PyPI publishes) stand in for that,
# and each wheel's RECORD lists the SHA-256 of every file in it.
wheels=(
    "pillow-13.0.0-cp315-cp315-win_amd64.whl d4737f50d23ddd11d6685faacbb9252887dde0bc7997127757247983d74399d6 https://files.pythonhosted.org/packages/44/05/fdb6a79aee10861165526b41b7b440e36ee1ff58613b2fbefe3acbf06d4f/pillow-13.0.0-cp315-cp315-win_amd64.whl"
    "ncnn-1.0.20261020-cp315-cp315-win_amd64.whl 88b831ae1208a70cfbbc2003933619c65cd8ccca5dc6bd31872fe525ac29a975 https://files.pythonhosted.org/packages/2b/c8/f7205c358e860712d57a9d6ff96011ffcbca6166650b2807385fa3b8fc4f/ncnn-1.0.20261020-cp315-cp315-win_amd64.whl"
    "numpy-2.5.5-cp315-cp315-win_amd64.whl ae9cfe4e985139c5f2db69d4310de7348bd0abc02cfdc06991c4419065f6fdca https://files.pythonhosted.org/packages/5a/7e/a4c5b4b30dbab285b380130dbf780bccece06de020221491058ea2c66310/numpy-2.5.5-cp315-cp315-win_amd64.whl"
)
mkdir -p refs/wheels "$dest/pylibs"
for wheel in "${wheels[@]}"; do
    read -r wheel_file wheel_sha256 wheel_url <<<"$wheel"
    if [[ ! -f refs/wheels/$wheel_file ]]; then
        curl -fsSL -o "refs/wheels/$wheel_file.part" "$wheel_url"
        mv "refs/wheels/$wheel_file.part" "refs/wheels/$wheel_file"
    fi
    echo "$wheel_sha256 *refs/wheels/$wheel_file" | sha256sum -c --quiet - ||
        { echo "refs/wheels/$wheel_file does not match its pinned SHA-256: delete it and run again" >&2; exit 1; }
    unzip -q "refs/wheels/$wheel_file" -d "$dest/pylibs"
done
cp "$dest"/pylibs/pillow-*.dist-info/licenses/LICENSE "$dest/licenses/Pillow-LICENSE.txt"
mkdir -p "$dest/licenses/numpy"
cp -r "$dest"/pylibs/numpy-*.dist-info/licenses/. "$dest/licenses/numpy/"
# The bundled Python must load both from pylibs/ alone (no site-packages, any working folder).
pylibs_dir=$(cygpath -w "$PWD/$dest/pylibs")
(cd / && "$OLDPWD/$dest/python/python.exe" -I -c "
import sys
sys.path.insert(0, sys.argv[1])
import ncnn, numpy, PIL, PIL.Image, PIL.ImageDraw, PIL.ImageFilter, PIL.ImageFont, PIL.DdsImagePlugin
assert numpy.__file__.startswith(sys.argv[1]) and PIL.__file__.startswith(sys.argv[1]), (numpy.__file__, PIL.__file__)
assert numpy.linalg.inv(numpy.eye(2)).trace() == 2          # numpy.libs' OpenBLAS loads
PIL.ImageFont.core.freetype2_version                         # FreeType is in
print('pylibs: numpy', numpy.__version__, '+ Pillow', PIL.__version__, 'load in the bundled Python')
" "$pylibs_dir") ||
    { echo "numpy / Pillow do not load in the bundled Python" >&2; exit 1; }

mkdir -p "$dest/scripts"   # the conversion of the player's eboot.bin at the first start
for script in prepare link_modules link_libc content_profile; do cp "scripts/$script.py" "$dest/scripts/"; done
cp shaders/recipe.zip "$dest/shaders/"
cp launcher/dw8.png "$dest/launcher/"
cp LICENSE README.md packaging/windows/README-Windows.txt "$dest/"
cp THIRD_PARTY_NOTICES.md "$dest/licenses/"

# Licenses of what is compiled in or shipped next to it.
cp gpu/third_party/fonts/LICENSE-Barlow.txt gpu/third_party/fonts/LICENSE-DejaVu.txt "$dest/licenses/"
cp gpu/third_party/wepoll/LICENSE "$dest/licenses/wepoll-LICENSE.txt"
cp gpu/third_party/httplib/LICENSE "$dest/licenses/cpp-httplib-LICENSE.txt"
cp gpu/third_party/imgui/LICENSE.txt "$dest/licenses/imgui-LICENSE.txt"
cp gpu/third_party/fsr-vulkan/LICENSE.txt "$dest/licenses/FSR-Vulkan-LICENSE.txt"
cp gpu/third_party/sirit/LICENSE.txt "$dest/licenses/sirit-LICENSE.txt"
cp gpu/third_party/half/LICENSE.txt "$dest/licenses/half-LICENSE.txt"
cp gpu/third_party/magic_enum/LICENSE "$dest/licenses/magic_enum-LICENSE.txt"
cp gpu/third_party/miniz/LICENSE "$dest/licenses/miniz-LICENSE.txt"
cp gpu/third_party/xbyak/COPYRIGHT "$dest/licenses/xbyak-COPYRIGHT.txt"
cp gpu/third_party/renderdoc/LICENSE* "$dest/licenses/" 2>/dev/null || true
cp third_party/LibAtrac9/LICENSE "$dest/licenses/LibAtrac9-LICENSE.txt" 2>/dev/null || true
cp packaging/windows/licenses/*.txt "$dest/licenses/"
# The license files of every MSYS2 package a shipped DLL comes from (licenses/msys2/<package>/).
msys2_root=${MSYS2_ROOT:-/c/msys64}
packages=$(cd "$dest/bin" && for dll in *.dll; do
    MSYS_NO_PATHCONV=1 "$msys2_root/usr/bin/pacman.exe" -Qqo "/clang64/bin/$dll" 2>/dev/null || true
done | sort -u)
missing=()
for package in $packages; do
    short=${package#mingw-w64-clang-x86_64-}
    src=$msys2_root/clang64/share/licenses/$short
    if [[ -d $src ]]; then
        mkdir -p "$dest/licenses/msys2/$short" && cp -r "$src"/. "$dest/licenses/msys2/$short/"
    else
        missing+=("$short")
    fi
done
printf '%s\n' $packages > "$dest/licenses/msys2/PACKAGES.txt"
{
    echo "The DLLs in bin\ come from these MSYS2 CLANG64 packages (PACKAGES.txt). Their license files"
    echo "are in the folders here where MSYS2 installs them. Licenses and complete sources of every"
    echo "package: https://packages.msys2.org/ and https://github.com/msys2/MINGW-packages"
    if ((${#missing[@]})); then echo "Packages without a license folder in MSYS2: ${missing[*]}"; fi
} > "$dest/licenses/msys2/README.txt"
find "$dest" -name __pycache__ -prune -exec rm -r {} +
# SHA256SUMS.txt: every file of the package, so a copy can be checked against the release.
(cd "$dest" && find . -type f ! -name SHA256SUMS.txt | LC_ALL=C sort | sed 's#^\./##' |
    while IFS= read -r f; do sha256sum "$f"; done | sed 's# \*#  #' > SHA256SUMS.txt)

mkdir -p dist
zip=dist/$name-$version.zip
rm -f "$zip"
# A standard zip with forward slashes (PowerShell's Compress-Archive writes backslashes).
python=${PYTHON:-}
for candidate in python python3; do
    [[ -n $python ]] && break
    p=$(command -v "$candidate" || true)
    [[ -n $p && $p != */WindowsApps/* ]] && python=$p
done
[[ -n $python ]] || { echo 'Need Python 3 for the zip (PYTHON=path)' >&2; exit 1; }
# Every entry gets the same fixed timestamp: zip times are local time and would reveal the
# builder's time zone.
"$python" - "$zip" out/stage "$name" <<'PYZIP'
import os, sys, zipfile
zip_path, root, name = sys.argv[1:4]
with zipfile.ZipFile(zip_path, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for folder, dirs, files in os.walk(os.path.join(root, name)):
        dirs.sort()
        rel_dir = os.path.relpath(folder, root).replace(os.sep, '/')
        z.writestr(zipfile.ZipInfo(rel_dir + '/', (2026, 1, 1, 0, 0, 0)), b'')
        for f in sorted(files):
            info = zipfile.ZipInfo(rel_dir + '/' + f, (2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            with open(os.path.join(folder, f), 'rb') as src:
                z.writestr(info, src.read())
PYZIP
rm -rf "dist/$name" && cp -r "$dest" "dist/$name"
(cd dist && sha256sum "$(basename "$zip")" | sed 's# \*#  #' > "$(basename "$zip").sha256")
cat "$zip.sha256"
du -sh "$dest" "$zip"
