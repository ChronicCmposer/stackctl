#!/usr/bin/env bash
#
# collector_py_test.sh — exercise the on-box collector against a temp spec:
# file framing and the per-glob missing-file marker. The collector path is
# injected by Bazel; python3 is the feature's own runtime prerequisite.
set -euo pipefail

collector="${1:?usage: collector_py_test.sh <collector.py>}"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

printf 'line-one\nline-two\n' > "$work/present.log"
missing="$work/missing.log"

spec_b64="$(python3 - "$work/present.log" "$missing" <<'PY'
import base64
import json
import sys

spec = {
    "version": 1,
    "sources": [
        {
            "type": "files",
            "globs": [sys.argv[1], sys.argv[2]],
        }
    ],
}
print(base64.b64encode(json.dumps(spec).encode()).decode())
PY
)"

out="$(STACKCTL_LOG_SPEC_B64="$spec_b64" STACKCTL_LOG_MAX_BYTES=1048576 \
    python3 "$collector")"

grep -qF "=== $work/present.log ===" <<<"$out"
grep -qF "line-one" <<<"$out"
grep -qF "line-two" <<<"$out"
grep -qF "=== $missing (missing) ===" <<<"$out"

printf 'collector_py_test: ok\n'
