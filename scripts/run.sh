#!/usr/bin/env bash
# Load the fixture config and print the resolved plan. No model call.
set -euo pipefail
cd "$(dirname "$0")/.."

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug >/dev/null
cmake --build build --target harness

export HARNESS_HOME="${HARNESS_HOME:-$PWD/src/harness/tests/fixtures/harness_home}"
export HARNESS_TEST_KEY="${HARNESS_TEST_KEY:-not-a-real-key}"
export HARNESS_TEST_ALLOWED="${HARNESS_TEST_ALLOWED:-visible}"

exec ./build/harness src/harness/tests/fixtures/config.json
