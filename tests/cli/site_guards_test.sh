#!/usr/bin/env bash
#
# site_guards_test.sh — instance-only verbs and `deploy --tag` must fail closed
# for PROJECT_KIND=site with exit 1 and an actionable message naming the verb and
# the project kind. No AWS call or credentials are needed.
set -euo pipefail

binary="${1:?usage: site_guards_test.sh <stackctl-binary>}"

root="$(mktemp -d)"
trap 'rm -rf "$root"' EXIT
mkdir -p "$root/deploy/aws" "$root/home" "$root/state"
: >"$root/MODULE.bazel"
cat >"$root/deploy/aws/.env" <<'ENV'
PROJECT=demo
REGION=us-east-1
PROJECT_KIND=site
DOMAIN_NAMES=cboyle.dev,www.cboyle.dev
CERTIFICATE_ARN=arn:aws:acm:us-east-1:123456789012:certificate/01234567-89ab-cdef-0123-456789abcdef
RELEASE_TARGETS=//site:dist
DEPLOY_PLUGIN=//tools:deploy-site
ENV

stderr_file="$root/stderr"
stdout_file="$root/stdout"

expect_guard() {
    local needle="$1"
    shift
    local got=0
    local rc=0
    HOME="$root/home" XDG_STATE_HOME="$root/state" \
        "$binary" --project "$root/deploy/aws" "$@" \
        >"$stdout_file" 2>"$stderr_file" || got=$?
    local error_text
    error_text="$(cat "$stderr_file")"
    if [ "$got" -ne 1 ]; then
        printf 'site_guards_test: expected exit 1 for %s, got %s: %s\n' \
            "$*" "$got" "$error_text" >&2
        rc=1
    fi
    case "$error_text" in
        *"$needle"*) ;;
        *)
            printf 'site_guards_test: message for %s lacks %s: %s\n' \
                "$*" "$needle" "$error_text" >&2
            rc=1
            ;;
    esac
    case "$error_text" in
        *PROJECT_KIND=site*) ;;
        *)
            printf 'site_guards_test: message for %s lacks PROJECT_KIND=site: %s\n' \
                "$*" "$error_text" >&2
            rc=1
            ;;
    esac
    return "$rc"
}

expect_guard "launch" launch
expect_guard "terminate" terminate
expect_guard "logs" logs collect --instance-id i-0123456789abcdef0
expect_guard "start" start
expect_guard "stop" stop
expect_guard "reset-ddns" reset-ddns
expect_guard "refresh-ami" refresh-ami
expect_guard "deploy --tag" deploy --tag v1.0.0

# The refusal must happen before AWS: stdout stays empty and stderr names only
# the guard, never an AWS error.
if [ -s "$stdout_file" ]; then
    printf 'site_guards_test: guard wrote to stdout\n' >&2
    exit 1
fi

printf 'site_guards_test: ok\n'
