#!/usr/bin/env bash
# What the iOS host tells of a press on a tab, the tab on screen pressed again included, end to end on a simulator of its
# own (packages/host/tests/ios_tab_again_app.m), as scripts/test-ios-edit-menu.sh runs its app: `TABAGAIN PASS` or it
# fails.
set -euo pipefail
cd "$(dirname "$0")/.."
INVAR_IOS_TEST_SRC=packages/host/tests/ios_tab_again_app.m INVAR_IOS_TEST_NAME=TabAgainTest INVAR_IOS_TEST_MARK=TABAGAIN \
  exec bash scripts/test-ios-edit-menu.sh
