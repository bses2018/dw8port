# Sourced by the Windows build/run scripts: puts the MSYS2 CLANG64 toolchain first on PATH.
# MSYS2_ROOT overrides the default C:/msys64.
msys2_root=${MSYS2_ROOT:-/c/msys64}
if [[ -d $msys2_root/clang64/bin ]]; then
    export PATH="$msys2_root/clang64/bin:$msys2_root/usr/bin:$PATH"
    export MSYSTEM=CLANG64
fi
# MSYS2's own shell can start without TMP/TEMP (from Git Bash): clang and windres need them.
if [[ -z ${TMP:-} || -z ${TEMP:-} ]] && command -v cygpath >/dev/null; then
    uc_tmp=$(cygpath -m /tmp)
    export TMP="$uc_tmp" TEMP="$uc_tmp" TMPDIR="$uc_tmp"
    unset uc_tmp
fi
