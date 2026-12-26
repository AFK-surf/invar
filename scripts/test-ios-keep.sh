#!/usr/bin/env bash
# Files kept faster than they can be asked about (@hostapi.keep), each asked about in its turn by UIKit's own Files
# sheet, end to end on a simulator of its own (packages/host/tests/ios_keep_app.m), as scripts/test-ios-edit-menu.sh
# runs its app: `KEEP PASS` or it fails.
set -euo pipefail
cd "$(dirname "$0")/.."
INVAR_IOS_TEST_SRC=packages/host/tests/ios_keep_app.m INVAR_IOS_TEST_NAME=KeepTest INVAR_IOS_TEST_MARK=KEEP \
  exec bash scripts/test-ios-edit-menu.sh
