/*
 * ssh.h — exec `ssh(1)`/`scp(1)` with the controlled argv of spec §4.
 *
 * stackctl never links a libssh. One argv builder produces the exact option
 * set shared by ssh and scp (BatchMode, IdentitiesOnly, UpdateHostKeys=no,
 * ControlMaster=no, ControlPath=none, dedicated UserKnownHostsFile,
 * StrictHostKeyChecking, HostKeyAlias=instance-id, ServerAliveInterval/
 * CountMax, Port, User); sshc_exec runs it with a timeout, trusts the
 * `STACKCTL_RC=<n>` final-line sentinel over ssh's own exit code, applies the
 * exit-255 reconnect-once rule, and tears children down as a process group
 * (SIGTERM, 5 s, SIGKILL).
 *
 * All public symbols are prefixed `sshc_`; pure C, no network dependencies.
 * Error model (CONTRACT.md): 0 on success, else a non-zero errno-style code.
 * sshc_exec() returns 0 for any completed remote execution and reports the
 * remote status through *remote_rc; ENOTCONN means the transport failed and the
 * remote status is unknown. A local exec failure (for example the tool is not
 * on PATH) is returned as its errno-style code (typically ENOENT), so callers
 * never confuse it with a remote command that exited 127.
 */

#ifndef STACKCTL_SSH_H
#define STACKCTL_SSH_H

#include <errno.h>
#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SSHC_KIND_SSH = 0,
    SSHC_KIND_SCP = 1
} sshc_kind;

typedef struct sshc_options {
    const char *identity;      /* -i <path> */
    const char *known_hosts;   /* UserKnownHostsFile=<path> */
    const char *instance_id;   /* HostKeyAlias=<instance-id> */
    int strict_yes;            /* 1 = yes, 0 = accept-new (single TOFU) */
    int port;                  /* Port=<n>; must be > 0 */
    const char *user;          /* User=<name> */
    int server_alive_interval; /* <=0 => 15 */
    int server_alive_count_max;/* <=0 => 3 */
} sshc_options;

/*
 * Build a heap-allocated NULL-terminated argv.
 *
 *   kind          ssh (adds -T, no forced TTY) or scp.
 *   opts          the shared option set above.
 *   operands      kind-specific trailing operands: for ssh the connection host
 *                 (public IP) followed by the remote command; for scp the
 *                 source/destination operands. May be NULL when count is 0.
 *   operand_count number of operands.
 *   argv_out      receives the argv on success; free with sshc_argv_free().
 *
 * Returns 0, EINVAL on bad arguments, or ENOMEM.
 */
int sshc_build_argv(sshc_kind kind, const sshc_options *opts,
                    const char *const *operands, size_t operand_count,
                    char ***argv_out);

/* Free an argv returned by sshc_build_argv(). Safe on NULL. */
void sshc_argv_free(char **argv);

typedef struct sshc_sentinel_spec {
    const char *prefix;          /* e.g. "STACKCTL_RC=" */
    const char *remote_rc_path;  /* e.g. /run/stackctl-setup.<nonce>/rc */
    char *const *reconnect_argv; /* one-shot reader used after exit 255 */
} sshc_sentinel_spec;

/*
 * Optional abort hook, checked every SSHC_POLL_MS while a child runs. Returning
 * non-zero tears the child's process group down (SIGTERM, 5 s, SIGKILL) and makes
 * sshc_exec() return EINTR. Mirrors libaws_set_abort_hook(); `user` is passed
 * through unchanged. Module-level state is deliberate: ssh runs one session per
 * verb.
 */
typedef int (*sshc_abort_fn)(void *user);
void sshc_set_abort_hook(sshc_abort_fn fn, void *user);

/*
 * Optional progress hook, invoked from the same thread as the child wait loop
 * while a child is still running (never from a signal handler). `elapsed_sec`
 * is whole seconds since the child started. This is how long, silent remote
 * work (the setup entrypoint importing container images) stays observable
 * without a second thread.
 *
 *   fn            NULL disables reporting.
 *   user          passed through unchanged.
 *   interval_sec  report cadence: > 0 = first report after that many seconds,
 *                 then no more often than that; <= 0 = report on every poll
 *                 (test seam; a run then produces several reports).
 *
 * Module-level state is deliberate, mirroring the abort hook: one session runs
 * at a time per verb. Install before sshc_exec() and clear it afterwards.
 */
typedef void (*sshc_progress_fn)(void *user, int elapsed_sec);
void sshc_set_progress_hook(sshc_progress_fn fn, void *user, int interval_sec);

/*
 * Execute argv, capturing stdout for sentinel parsing.
 *
 *   argv        NULL-terminated command (e.g. from sshc_build_argv).
 *   timeout_sec wall-clock limit; <= 0 means no limit. On expiry the child
 *               process group receives SIGTERM, is given 5 s, then SIGKILL,
 *               and ETIMEDOUT is returned.
 *   sentinel    optional; when set, the last non-empty stdout line is parsed
 *               for `<prefix><n>` and that value wins over ssh's exit code.
 *   remote_rc   receives the remote exit status on success.
 *
 * If argv exits 255 without a sentinel and sentinel->reconnect_argv is set, it
 * is run once and its output parsed as the remote status (reading the on-box
 * rc file). Otherwise a 255 is a transport failure (ENOTCONN).
 */
int sshc_exec(char *const argv[], int timeout_sec,
              const sshc_sentinel_spec *sentinel, int *remote_rc);

/*
 * Identical to sshc_exec(), but every stdout byte not consumed as a sentinel
 * line is written verbatim to `stdout_sink`. `stdout_sink == NULL` behaves
 * exactly like sshc_exec(). Sentinel parsing (when sentinel is non-NULL) uses
 * only the in-memory capture; bytes starting with the sentinel prefix are not
 * written to the sink. Returns 0 on a completed remote execution (remote status
 * in *remote_rc), ETIMEDOUT on timeout, EIO if the sink write fails, or the
 * transport classification sshc_exec() returns (ENOTCONN/SSHC_EAUTH/local
 * exec errno). Timeout/abort/255 semantics are unchanged.
 */
int sshc_exec_capture(char *const argv[], int timeout_sec,
                      const sshc_sentinel_spec *sentinel, int *remote_rc,
                      FILE *stdout_sink);

/*
 * sshc_exec() classification for an SSH exit 255 whose stderr identifies an
 * authentication/key rejection (for example "Permission denied (publickey)"),
 * as opposed to a transport failure (ENOTCONN). Distinct from the local exec
 * errno values (ENOENT/ENOEXEC/EACCES) so callers can lead with the local key
 * diagnostic instead of the OPERATOR_CIDR hint.
 */
#define SSHC_EAUTH EKEYREJECTED

#ifdef __cplusplus
}
#endif

#endif /* STACKCTL_SSH_H */
