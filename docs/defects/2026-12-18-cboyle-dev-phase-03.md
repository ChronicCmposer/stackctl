# Defect log — cboyle.dev plan phase 03 (stackctl canonical site templates)

- Date: 2026-12-18
- Repo: /var/lib/opencode/dev/stackctl @ f4c3374 (base; phases 01-03 in working tree)
- Scope: `deploy/stackctl-site-operator.yaml`, `deploy/stackctl-site-infra.yaml`,
  `deploy/BUILD.bazel`, `deploy/check/BUILD.bazel`, `deploy/check/template_check_test.c`
- Tests: `bazel query 'tests(//deploy/...)'`; `bazel test //deploy/check:template_check_test` (PASS);
  both templates pass `template_check` site modes (exit 0); `bazel build //:stackctl` (PASS);
  `bazel test //...` (38 PASS); `bazel run //tools/lint:lint-yaml` (PASS); `git diff --check` (clean)

| ID | Category | Severity | Location | Description | Resolution |
| --- | --- | --- | --- | --- | --- |
| D-03-01 | Factual | Medium | `site-infra.yaml:112` | `!Split` on list Ref. | Fixed: `!Ref DomainNames`. |
| D-03-02 | Missing/Underspecified | Medium | `operator.yaml:45` | Handler grants. | Fixed: added lifecycle. |
| D-03-03 | Consistency | Low | `site_infra_valid.yaml:70` | `!Split` + bad var. | Open: fixture only. |
| D-03-04 | Process/Usability | Low | `stackctl-site-*.yaml:1` | Header v0.3.4. | Open: align at release. |

Self-review also checked: no instance-only resources or fields (`InstanceType`, `ImageId`, `KeyName`, `VpcId`);
`CertificateArn` is the only cert source; both 403 and 404 map to 200 `/index.html`; bucket names derive from
`DomainNames[0]` as `<domain>` and `<domain>-video`; no `Expiration` lifecycle; both buckets private with SSE-S3,
versioning Suspended, and retain policies; checker test re-run after final edit. No other defects found.
