#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
binary=$(mktemp "${TMPDIR:-/tmp}/xia-voice-test.XXXXXXXX")
trap 'unlink "$binary"' EXIT
"${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -I"$root/main" "$root/tests/logic_test.cpp" -o "$binary"
"$binary"
