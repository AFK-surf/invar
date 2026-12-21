#!/usr/bin/env bash
# Run inside the seed job's remaining build budget. The workspace build alone
# omits cached C stubs, release objects and the CLI's separate preview workspace.
set -euo pipefail
python3 scripts/invar test --jobs 4 --filter __invar_cas_warm__
python3 scripts/invar test --no-run --jobs 4
INVAR_CLI_TEST_TMP_DIR="$RUNNER_TEMP/invar-cli-e2e" python3 scripts/test-invar-shot-preview.py --build-only
"$PIONC" build --jobs 4 "$PWD/packages/lg_shots" -o "$RUNNER_TEMP/shot"
"$PIONC" build --release -o "$RUNNER_TEMP/mt" "$PWD/examples/worker_app/mt_stress"
"$PIONC" test --no-run --release packages/damage/parity
