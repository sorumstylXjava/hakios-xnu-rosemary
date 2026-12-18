#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
out=$(mktemp -d "${TMPDIR:-/tmp/opencode}/touch-replay-test.XXXXXXXX")
trap 'rm -f "$out/test_replay"; rmdir "$out"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I userland/src \
    tools/touch-replay-test/test_replay.c userland/src/touch_replay.c -o "$out/test_replay"
"$out/test_replay"
