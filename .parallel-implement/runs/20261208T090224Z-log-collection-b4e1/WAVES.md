# Waves — 20261208T090224Z-log-collection-b4e1

## Wave 1 — Foundation seams
depends-on: -
consumes: -
verify: build,test,lint
| lane | owner | globs |
|---|---|---|
| w1-lint | coder | tools/lint/** |
| w1-ssh | coder | core/ssh/ssh.h;core/ssh/ssh.c;core/ssh/ssh_test.c;core/ssh/BUILD.bazel |

## Wave 2 — Collector library and config key
depends-on: 1
consumes: core/ssh/ssh.h
verify: build,test,lint
| lane | owner | globs |
|---|---|---|
| w2-collector | coder | core/logs/**;core/cli/launch/common/** |
| w2-config | coder | core/config/** |

## Wave 3 — Verb and terminate/launch integration
depends-on: 2
consumes: core/logs/logs.h,core/config/config.h
verify: build,test,lint
| lane | owner | globs |
|---|---|---|
| w3-verb | coder | core/cli/logs/**;core/cli/dispatch/**;core/cli/common/**;core/cli/cli.h;tests/cli/**;tests/contract/** |
| w3-terminate | coder | core/cli/terminate/** |
| w3-launch | coder | core/cli/launch/** |

## Wave 4 — Integration tests and documentation
depends-on: 3
consumes: core/cli/logs/logs.c,core/cli/terminate/terminate.c
verify: build,test,lint
| lane | owner | globs |
|---|---|---|
| w4-e2e | coder | tests/e2e/**;tests/BUILD.bazel |
| w4-docs | coder | README.md;docs/** |

## Wave 5 — Contributor doc verb count
depends-on: 4
consumes: -
verify: -
| lane | owner | globs |
|---|---|---|
| w5-agents | coder | AGENTS.md |

## Terminal stage (reserved)
