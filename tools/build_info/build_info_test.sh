#!/usr/bin/env bash
#
# build_info_test.sh — verifies the BUILD-INFO.txt manifest writer against a
# stamped status file, an empty/partial status file, and a bad invocation.
set -euo pipefail

writer="${1:?usage: build_info_test.sh <build_info_writer>}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

fail() {
    printf 'build_info_test: %s\n' "$1" >&2
    exit 1
}

cat >"$work/stable-status.txt" <<'EOF'
BUILD_SCM_STATUS clean
STABLE_GIT_TAG v1.4.2
STABLE_GIT_COMMIT 0123456789abcdef0123456789abcdef01234567
OTHER_KEY ignored
EOF

"$writer" "$work/stable-status.txt" "$work/BUILD-INFO.txt"
expected=$'GIT_TAG=v1.4.2\nGIT_COMMIT=0123456789abcdef0123456789abcdef01234567'
actual="$(<"$work/BUILD-INFO.txt")"
[[ "$actual" == "$expected" ]] ||
    fail "stamped manifest mismatch: $actual"

# Last value for a key wins; missing keys fall back to "unknown".
cat >"$work/partial-status.txt" <<'EOF'
STABLE_GIT_TAG v0.0.1
STABLE_GIT_TAG v9.9.9
EOF

"$writer" "$work/partial-status.txt" "$work/partial-BUILD-INFO.txt"
expected=$'GIT_TAG=v9.9.9\nGIT_COMMIT=unknown'
actual="$(<"$work/partial-BUILD-INFO.txt")"
[[ "$actual" == "$expected" ]] ||
    fail "partial manifest mismatch: $actual"

# Empty status file falls back entirely.
: >"$work/empty-status.txt"
"$writer" "$work/empty-status.txt" "$work/empty-BUILD-INFO.txt"
expected=$'GIT_TAG=unknown\nGIT_COMMIT=unknown'
actual="$(<"$work/empty-BUILD-INFO.txt")"
[[ "$actual" == "$expected" ]] ||
    fail "empty manifest mismatch: $actual"

# Wrong argument count fails.
if "$writer" "$work/stable-status.txt" >/dev/null 2>&1; then
    fail "writer accepted a missing output path"
fi

# Missing input file fails.
if "$writer" "$work/missing.txt" "$work/none.txt" >/dev/null 2>&1; then
    fail "writer accepted a missing status file"
fi

printf 'build_info_test: PASS\n'
