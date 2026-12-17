#!/usr/bin/env bash
# Build and run the feedback-pow unit test against Qt Core from nixpkgs.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${TMPDIR:-/tmp}/test_feedback_pow
Q=$(nix build --no-link --print-out-paths nixpkgs#qt6.qtbase | grep -v -- "-[a-z]*$" | head -1)
GCC=$(nix build --no-link --print-out-paths nixpkgs#gcc | grep -v -- "-man$" | head -1)
"$GCC/bin/g++" -std=c++17 -O2 -fPIC -I"$Q/include" -I"$Q/include/QtCore" \
  "$here/test_feedback_pow.cpp" "$here/../FeedbackPow.cpp" -o "$out" \
  -L"$Q/lib" -lQt6Core -Wl,-rpath,"$Q/lib"
"$out"
