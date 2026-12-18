#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 okanon
# SPDX-License-Identifier: Apache-2.0
#
# Usage: notices_compare.sh DIST_DIR

set -euo pipefail
shopt -s nullglob

readonly SUMMARY_LIMIT=$((900 * 1024))

dist=${1:?usage: notices_compare.sh DIST_DIR}
summary=${GITHUB_STEP_SUMMARY:-/dev/stdout}
diff_dir=${NOTICES_DIFF_DIR:-notices-diff}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

say() { printf '%s\n' "$*" >> "$summary"; }

annotate() {
  if [[ -n ${GITHUB_ACTIONS:-} ]]; then
    echo "::$1::$2"
  else
    echo "$1: $2" >&2
  fi
}

warn() { annotate warning "$*"; say "**Warning:** $*"; }
fail() { annotate error "$*"; say "**Error:** $*"; exit 1; }

latest_release() {
  local tag
  if tag=$(gh release view --json tagName -q .tagName 2>"$work/gh.err"); then
    printf '%s\n' "$tag"
  elif grep -qi 'release not found' "$work/gh.err"; then
    return 0
  else
    cat "$work/gh.err" >&2
    return 1
  fi
}

notices() {
  unzip -p "$1" '*/THIRD_PARTY_NOTICES.md' 2>/dev/null \
    | sed '/^## Additional notices/,$d'
}

summary_room() {
  local used=0
  if [[ -f $summary ]]; then
    used=$(wc -c < "$summary")
  fi
  echo $((SUMMARY_LIMIT - used))
}

head_bytes() {
  LC_ALL=C awk -v max="$2" '{ n += length($0) + 1; if (n > max) exit; print }' "$1"
}

print_diff() {
  local board=$1 file=$2
  local room=$(( $(summary_room) - 1024 ))

  if (( $(wc -c < "$file") <= room )); then
    { echo '~~~diff'; cat "$file"; echo '~~~'; } >> "$summary"
    return
  fi

  mkdir -p "$diff_dir"
  cp "$file" "$diff_dir/$board.diff"
  if (( room > 0 )); then
    { echo '~~~diff'; head_bytes "$file" "$room"; echo '~~~'; } >> "$summary"
  fi
  warn "$board: the diff is too large for the job summary." \
       "The full diff is in $diff_dir/$board.diff."
}

compare_board() {
  local zip=$1 board old rc=0
  board=$(basename "$zip" "$suffix.zip")
  old="$work/prev/$board-$prev.zip"

  say "### $board"

  notices "$zip" > "$work/new.md" \
    || fail "$board: no THIRD_PARTY_NOTICES.md in $(basename "$zip")."

  if [[ ! -f $old ]]; then
    say "No zip for this board in $prev."
    return
  fi
  if ! notices "$old" > "$work/old.md"; then
    say "No THIRD_PARTY_NOTICES.md in the $prev zip."
    return
  fi

  diff -u --label "$prev" --label "$current" \
    "$work/old.md" "$work/new.md" > "$work/notices.diff" || rc=$?
  case $rc in
    0) say "No changes." ;;
    1) print_diff "$board" "$work/notices.diff" ;;
    *) fail "$board: diff failed (exit status $rc)." ;;
  esac
}

suffix=""
current=${GITHUB_SHA:-local}
current=${current::7}
if [[ ${GITHUB_REF:-} == refs/tags/v* ]]; then
  suffix="-$GITHUB_REF_NAME"
  current=$GITHUB_REF_NAME
fi

zips=("$dist"/*.zip)
(( ${#zips[@]} > 0 )) || fail "No zip found in $dist."

prev=$(latest_release) || fail "Could not look up the latest release (see the log)."
if [[ -z $prev ]]; then
  say "No published release to compare with."
  exit 0
fi
if [[ $prev == "$current" ]]; then
  say "$current is itself the latest published release; nothing to compare."
  exit 0
fi

say "Compared: $prev -> $current (Additional notices excluded)"

mkdir -p "$work/prev"
if ! gh release download "$prev" -p '*.zip' -D "$work/prev" 2>"$work/gh.err"; then
  warn "Could not download the zips of $prev: $(tr '\n' ' ' < "$work/gh.err")"
fi

for zip in "${zips[@]}"; do
  compare_board "$zip"
done
