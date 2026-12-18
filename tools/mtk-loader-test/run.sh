#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
out=$(mktemp -d "${TMPDIR:-/tmp/opencode}/mtk-loader-test.XXXXXXXX")
trap 'rm -f "$out/test_run_state"; rmdir "$out"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I mtk/loader \
    tools/mtk-loader-test/test_run_state.c -o "$out/test_run_state"
"$out/test_run_state"
