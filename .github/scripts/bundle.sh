#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 okanon
# SPDX-License-Identifier: Apache-2.0
#
# Package a finished build into a release zip for one board.
# Run from the directory where out/ should be created (the workspace root in CI):
#   out/<pkg>.zip                  firmware (hex, uf2), THIRD_PARTY_NOTICES.md, LICENSE
#   out/<pkg>-sbom_<domain>.spdx
# <pkg> is NAME, followed by -<tag> on v* tag builds.
#
# Usage: bundle.sh NAME

set -euo pipefail
shopt -s nullglob

name=${1:?usage: bundle.sh NAME}

fw_dir=$(cd "$(dirname "$0")/../.." && pwd)
build_dir="$fw_dir/build"
image_dir="$build_dir/app/zephyr"

pkg=$name
if [[ ${GITHUB_REF:-} == refs/tags/v* ]]; then
  pkg="$name-$GITHUB_REF_NAME"
fi
stage="pkg/$pkg"

sboms=("$build_dir"/sbom_*.spdx)
if (( ${#sboms[@]} == 0 )); then
  echo "ERROR: no SBOM in $build_dir; run notices_generate.sh first" >&2
  exit 1
fi

rm -rf "$stage"
mkdir -p "$stage" out

cp "$image_dir/zephyr.hex"             "$stage/$pkg.hex"
cp "$image_dir/zephyr.uf2"             "$stage/$pkg.uf2"
cp "$build_dir/THIRD_PARTY_NOTICES.md" "$stage/"
cp "$fw_dir/LICENSE"                   "$stage/"

(cd pkg && python3 -m zipfile -c "../out/$pkg.zip" "$pkg")

for sbom in "${sboms[@]}"; do
  cp "$sbom" "out/$pkg-$(basename "$sbom")"
done

ls -l out
python3 -m zipfile -l "out/$pkg.zip"
