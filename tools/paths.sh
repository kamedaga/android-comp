# tools/*.sh からリポジトリ直下で読み込む。通常は記録済みの submodule を使う。
cap=$(realpath -m "${CAPCOMP_DIR:-capcomp}")
if [[ ! -f "$cap/tools/build.sh" ]]; then
    if [[ -n ${CAPCOMP_DIR:-} ]]; then
        echo "CAPCOMP_DIR does not point to capcomp: $cap" >&2
    else
        echo "Initialize capcomp first: git submodule update --init --recursive" >&2
    fi
    exit 1
fi
lab=$(realpath -m "${L4RE_LAB_DIR:-$cap/l4re}")
out=$lab/build/l4re-amd64
src=$lab/l4re-snapshot-26.09.0/src/l4
if [[ ! -f "$out/Makefile" ]]; then
    echo "Build L4Re with make -C \"$cap\" l4re-build or set L4RE_LAB_DIR" >&2
    exit 1
fi
