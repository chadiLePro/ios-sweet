#!/bin/bash
# Build the A52Q kernel on Linux/WSL from the committed sources, without a Mac.
#   tools/a52q_build_kernel.sh ARTIFACT_DIR WORK_DIR LLVM18_BIN LD64 [BASE_COMMIT]
# ARTIFACT_DIR is the unpacked artifact of a full CI build, BASE_COMMIT the commit
# that build was made from. See docs/A52Q-BUILD.md. Builds HEAD (or $SOURCE_COMMIT).
set -euo pipefail
[ $# -ge 4 ] || { sed -n '2,5p' "$0"; exit 2; }
artifact=$(realpath "$1"); mkdir -p "$2"; work=$(realpath "$2"); llvm=$(realpath "$3"); ld=$(realpath "$4")
base=${5:-6db3a4d}; repo=$(git -C "$(dirname "$0")" rev-parse --show-toplevel); head=${SOURCE_COMMIT:-HEAD}
export PYTHONDONTWRITEBYTECODE=1
src=$(mktemp -d "$work/src.XXXXXX"); trap 'rm -rf "$src"' EXIT
for pair in "base $base" "new $head"; do
    set -- $pair; mkdir "$src/$1"
    git -C "$repo" archive "$2" shim tools xnu | tar x -C "$src/$1"
done
rm -f "$work/kernel.development.a52q"
python3 "$src/new/tools/a52q_local_relink.py" --artifact "$artifact" --base-source "$src/base" \
    --work "$work" --llvm "$llvm" --ld "$ld"
echo "kernel: $work/kernel.development.a52q (source $(git -C "$repo" rev-parse --short "$head"))"
