#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 okanon
# SPDX-License-Identifier: Apache-2.0
#
# Generate the SBOM and THIRD_PARTY_NOTICES.md for a finished build.
#
# Usage:
#   .github/scripts/notices_generate.sh [BUILD_DIR] [extra options for spdx_to_notices.py]
#
# Optional environment variables:
#   PRODUCT, SBOM_CACHE_DB, SBOM_LICENSE_DETECTORS

set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)

build_dir=$(cd "${1:-build}" && pwd)
shift || true

product=${PRODUCT:-"gregario-hrm firmware"}

domain="app"
spdx="$build_dir/sbom_${domain}.spdx"

die() {
  echo "ERROR: $*" >&2
  exit 1
}

repo_name() {
  if [ -n "${GITHUB_REPOSITORY:-}" ]; then
    echo "$GITHUB_REPOSITORY"
    return
  fi

  local url
  url=$(git -C "$script_dir" remote get-url origin 2>/dev/null) || return 0
  url=${url%.git}
  url=${url%/}
  echo "$url" | sed -E 's#^.*[:/]([^/:]+/[^/]+)$#\1#'
}

exclude_opts=(--exclude app --exclude manifest)
repo=$(repo_name)
if [ -n "$repo" ]; then
  exclude_opts+=(--exclude "$repo")
fi

sbom_cache_opts=()

if [ -n "${SBOM_CACHE_DB:-}" ]; then
  sbom_cache_dir=$(dirname "$SBOM_CACHE_DB")
  mkdir -p "$sbom_cache_dir"

  rm -f "$sbom_cache_dir"/new-cache-database*.json "$sbom_cache_dir"/*.new
  sbom_cache_opts+=(--output-cache-database "$sbom_cache_dir/new-cache-database.json")

  if [ -f "$SBOM_CACHE_DB" ]; then
    detectors=${SBOM_LICENSE_DETECTORS:-"spdx-tag,full-text,external-file,git-info,cache-database"}
    sbom_cache_opts+=(--license-detectors "$detectors" --input-cache-database "$SBOM_CACHE_DB")
    echo "Using SBOM license cache: $SBOM_CACHE_DB"
  else
    echo "No SBOM license cache yet; a new one will be written to $SBOM_CACHE_DB"
  fi
fi

rm -f "$build_dir"/sbom_*.spdx

west ncs-sbom -d "$build_dir" \
  --output-spdx "$build_dir/sbom.spdx" \
  "${sbom_cache_opts[@]}"

[ -f "$spdx" ] || die "west ncs-sbom did not write $spdx (is the sysbuild domain \"$domain\"?)"

if [ -n "${SBOM_CACHE_DB:-}" ]; then
  mapfile -t new_caches < <(find "$sbom_cache_dir" -maxdepth 1 -name "new-cache-database*.json")

  if [ "${#new_caches[@]}" -eq 1 ]; then
    mv "${new_caches[0]}" "$SBOM_CACHE_DB"
    echo "Updated SBOM license cache: $SBOM_CACHE_DB"
  else
    echo "WARNING: expected one new SBOM cache file, found ${#new_caches[@]}; cache not updated" >&2
    rm -f "${new_caches[@]}"
  fi
fi

picolibc=""

for root in "${ZEPHYR_SDK_INSTALL_DIR:-}" /opt/nordic/ncs/toolchains /opt /root/ncs "$HOME/ncs"; do
  if [ -z "$root" ] || [ ! -d "$root" ]; then
    continue
  fi
  picolibc=$(find "$root" -type d -path "*arm-zephyr-eabi/share/licenses/picolibc" \
    2>/dev/null | head -n 1)
  [ -n "$picolibc" ] && break
done

[ -n "$picolibc" ] || die "picolibc license directory not found in the Zephyr SDK"

python3 "$script_dir/spdx_to_notices.py" "$spdx" \
  --product "$product" \
  "${exclude_opts[@]}" \
  --rename "zephyr=Zephyr SDK toolchain (runtime libraries)" \
  --ignore-license "LicenseRef-west-ncs-sbom-newlib-runtime:the C library is picolibc; its notices are reproduced under Additional notices" \
  --extra-notice "$picolibc/COPYING.picolibc" \
  --licenses-dir "$build_dir/.license-cache" \
  -o "$build_dir/THIRD_PARTY_NOTICES.md" \
  "$@"
