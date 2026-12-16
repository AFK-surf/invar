#!/usr/bin/env bash
set -euo pipefail

PIONC="${PIONC:-pionc}"
if [ "$#" -gt 0 ]; then
  PKGS=("$@")
else
  PKGS=("packages/ui")
fi

RATES=(60 120 24 7)
STATUS=()
FAILED=0

echo "==> Invar multi-FPS determinism check (${RATES[*]} fps) on: ${PKGS[*]}"
for rate in "${RATES[@]}"; do
  echo ""
  echo "--- -D INVAR_TEST_FPS=${rate} ---"
  RATE_OK=1
  for pkg in "${PKGS[@]}"; do
    echo "  [pkg=${pkg}]"
    if ! "${PIONC}" test -D "INVAR_TEST_FPS=${rate}" "${pkg}"; then
      RATE_OK=0
    fi
  done
  if [ "${RATE_OK}" -eq 1 ]; then
    STATUS+=("PASS")
  else
    STATUS+=("FAIL")
    FAILED=1
  fi
done

echo ""
echo "=== FPS Check Summary ==="
for i in "${!RATES[@]}"; do
  printf "  %3s fps : %s\n" "${RATES[$i]}" "${STATUS[$i]}"
done

exit "${FAILED}"
