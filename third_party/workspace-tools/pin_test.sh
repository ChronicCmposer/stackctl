#!/usr/bin/env bash
#
# pin_test.sh — verifies the pinned workspace-tools archives and that the host
# architecture's materialized binaries resolve. The unstamped workspace_status
# path must not touch Git, so this is hermetic.
set -euo pipefail

workspace_status="${1:?usage: pin_test.sh <workspace_status> <publish> <pin_amd64> <pin_arm64>}"
publish="${2:?usage: pin_test.sh <workspace_status> <publish> <pin_amd64> <pin_arm64>}"
pin_amd64="${3:?usage: pin_test.sh <workspace_status> <publish> <pin_amd64> <pin_arm64>}"
pin_arm64="${4:?usage: pin_test.sh <workspace_status> <publish> <pin_amd64> <pin_arm64>}"

fail() {
    printf 'pin_test: %s\n' "$1" >&2
    exit 1
}

[[ -x "$workspace_status" ]] || fail "workspace_status is not executable"
[[ -x "$publish" ]] || fail "publish is not executable"

amd64="$(<"$pin_amd64")"
arm64="$(<"$pin_arm64")"

[[ "$amd64" == *'"url": "https://github.com/ChronicCmposer/workspace-tools/releases/download/v0.1.1/workspace-tools-linux-amd64-v0.1.1.tar.gz"'* ]] ||
    fail "amd64 pin URL changed"
[[ "$amd64" == *'"sha256": "6af40529d7c6bcc6646fb398597576d87497ce66aa22ab2d7894861e4fc0a511"'* ]] ||
    fail "amd64 pin sha256 changed"
[[ "$arm64" == *'"url": "https://github.com/ChronicCmposer/workspace-tools/releases/download/v0.1.1/workspace-tools-linux-arm64-v0.1.1.tar.gz"'* ]] ||
    fail "arm64 pin URL changed"
[[ "$arm64" == *'"sha256": "67973e6daf26299d0a0fcab62dab218a13a7fe655f625c6de9e81081e9eaefca"'* ]] ||
    fail "arm64 pin sha256 changed"

# Unstamped invocation emits the placeholder provenance and exits 0.
output="$("$workspace_status")"
expected=$'STABLE_GIT_TAG v0.0.0\nSTABLE_GIT_COMMIT 0000000000000000000000000000000000000000'
[[ "$output" == "$expected" ]] ||
    fail "unstamped workspace_status output mismatch: $output"

printf 'pin_test: PASS\n'
