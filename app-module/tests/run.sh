#!/usr/bin/env bash
# Unit tests for feedback_core, against Qt Core only (no Logos SDK, no libsodium):
#   logic_test   src/FeedbackLogic.*  (the decisions ported from feedback_ui's net.js and rln.js)
#   engine_test  src/FeedbackEngine.* (bring-up, send, confirm, queue, RLN read, every refusal)
# Builds into $TMPDIR. Needs a Qt 6 with pkg-config files; without one on PATH it runs itself in a nix shell.
set -eu
cd "$(dirname "$0")/.."
if ! pkg-config --exists Qt6Core 2>/dev/null; then
    exec nix shell nixpkgs#qt6.qtbase nixpkgs#pkg-config nixpkgs#gcc --command "$0" "$@"
fi
out=${TMPDIR:-/tmp}/feedback_core_tests
mkdir -p "$out"
cxx() { c++ -std=c++17 -Wall -Wextra -Werror -fPIC -Isrc -Itests -DFIXTURES="\"$PWD/tests/fixtures\"" "$@" $(pkg-config --cflags --libs Qt6Core); }
cxx tests/logic_test.cpp src/FeedbackLogic.cpp -o "$out/logic_test"
cxx tests/engine_test.cpp src/FeedbackEngine.cpp src/FeedbackLogic.cpp -o "$out/engine_test"
rc=0
for t in logic_test engine_test; do
    echo "== $t"
    "$out/$t" || rc=1
done
exit $rc
