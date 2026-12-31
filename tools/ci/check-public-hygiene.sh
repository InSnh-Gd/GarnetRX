#!/usr/bin/env bash
# Generic public-repository hygiene gate for Garnet CI and local pre-commit checks.
# Scans tracked files for private local paths, RFC 1918 LAN addresses, hardcoded
# Homebrew prefixes, single-build macOS pins, shared ops-header drift, shell
# syntax errors, and raw Markdown backticks in CLI output.
set -euo pipefail

TARGET=${1:-$(git rev-parse --show-toplevel)}
SCRIPT_REL="tools/ci/check-public-hygiene.sh"

echo "=== 1. Local home-directory path scan ==="
home_hits=$(git -C "$TARGET" grep -nE '(/home/[A-Za-z0-9._-]+/|/Users/[A-Za-z0-9._-]+/)' \
  -- ':!*.patch' ':!*.md' ':!*/tests/*' ':!*/Tests/*' ":!$SCRIPT_REL" 2>/dev/null \
  | grep -Ev '/Users/Shared/|/Users/runner/|/home/runner/' || true)
if [ -n "$home_hits" ]; then
  printf '%s\n' "$home_hits"
  echo "FAIL: hardcoded personal home-directory path found in tracked files" >&2
  exit 1
fi
echo "PASS: no personal home-directory paths (0 hits)"

echo "=== 2. RFC 1918 private IPv4 address scan ==="
rfc1918_re='(^|[^0-9.])(10\.[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}|172\.(1[6-9]|2[0-9]|3[01])\.[0-9]{1,3}\.[0-9]{1,3}|192\.168\.[0-9]{1,3}\.[0-9]{1,3})([^0-9.]|$)'
if git -C "$TARGET" grep -nE "$rfc1918_re" \
  -- ':!*.patch' ':!*.md' ':!*/tests/*' ':!*/Tests/*' \
     ':!src/garnet/src/dcn/dml21/*' ':!src/garnet/src/amd/include/*' \
     ":!$SCRIPT_REL"; then
  echo "FAIL: RFC 1918 private IPv4 literal found in tracked files" >&2
  exit 1
fi
echo "PASS: no RFC 1918 private IPv4 literals (0 hits)"

echo "=== 3. Hardcoded Homebrew prefix scan ==="
if git -C "$TARGET" grep -nE '/[o]pt/homebrew' \
  -- ':!*.patch' ':!*.md' ':!*/tests/*' ':!*/Tests/*' \
     ':!tools/rdna4/radv-app.sh' ":!$SCRIPT_REL"; then
  echo "FAIL: hardcoded Homebrew prefix found in tracked code or scripts" >&2
  exit 1
fi
echo "PASS: no hardcoded Homebrew prefixes (0 hits)"

echo "=== 4. Single-build macOS pin scan in production source ==="
build_pin_hits=$(git -C "$TARGET" grep -nE '"2[45][A-Z][0-9]{2,4}[a-z]?"' \
  -- 'src/' ':!*/tests/*' ':!*/Tests/*' ':!*.md' 2>/dev/null \
  | grep -Ev '^[^:]+:[0-9]+:[[:space:]]*(//|/\*|\*|#)' || true)
if [ -n "$build_pin_hits" ]; then
  printf '%s\n' "$build_pin_hits"
  echo "FAIL: single-build macOS pin literal found in production code" >&2
  exit 1
fi
echo "PASS: no single-build macOS pin literals in production code (0 hits)"

echo "=== 5. Shared ops-header byte parity ==="
for hdr in GarnetDisplayOps.h GarnetMetalOps.h GarnetBootArgs.h GarnetPciIds.h GarnetUserspaceABI.h GarnetKextLock.h; do
  if [ -f "$TARGET/src/garnet/src/$hdr" ] || [ -f "$TARGET/src/garnet-accel/src/$hdr" ]; then
    cmp -s "$TARGET/src/garnet/src/$hdr" "$TARGET/src/garnet-accel/src/$hdr" || {
      echo "FAIL: $hdr drifted between src/garnet and src/garnet-accel" >&2
      exit 1
    }
  fi
done
echo "PASS: shared Garnet/GarnetAccel headers are byte-identical"

echo "=== 6. Shell syntax validation (bash -n) ==="
sh_checked=0
while IFS= read -r rel; do
  [ -n "$rel" ] && [ -f "$TARGET/$rel" ] || continue
  first=$(head -n 1 "$TARGET/$rel")
  case "$first" in
    *bash*|*/sh*)
      bash -n "$TARGET/$rel"
      sh_checked=$((sh_checked + 1))
      ;;
  esac
done < <(git -C "$TARGET" ls-files -- '*.sh')
echo "PASS: bash -n clean across $sh_checked tracked shell script(s)"

echo "=== 7. Raw Markdown backticks in GarnetCLI print(...) ==="
cli_bt_hits=""
while IFS= read -r rel; do
  [ -n "$rel" ] && [ -f "$TARGET/$rel" ] || continue
  hit=$(awk -v fname="$rel" '
    function delta_parens(s,    n1, n2, t1, t2) {
      t1 = s; n1 = gsub(/\(/, "", t1)
      t2 = s; n2 = gsub(/\)/, "", t2)
      return n1 - n2
    }
    {
      line = $0
      if (line ~ /^[[:space:]]*\/\//) next
      if (depth == 0 && line ~ /(^|[^A-Za-z0-9_])print\(/) in_call = 1
      if (in_call) {
        if (line ~ /"/ && line ~ /`[^`]+`/) printf "%s:%d:%s\n", fname, NR, line
        depth += delta_parens(line)
        if (depth <= 0) { depth = 0; in_call = 0 }
      }
    }
  ' "$TARGET/$rel")
  if [ -n "$hit" ]; then
    cli_bt_hits="${cli_bt_hits}${hit}"$'\n'
  fi
done < <(git -C "$TARGET" ls-files -- 'src/garnet-app/Sources/GarnetCLI/*.swift')
if [ -n "$cli_bt_hits" ]; then
  printf '%s' "$cli_bt_hits"
  echo "FAIL: raw Markdown backticks found in GarnetCLI print(...) output" >&2
  exit 1
fi
echo "PASS: no raw Markdown backticks in GarnetCLI print(...)"
