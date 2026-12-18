"""Local publish rule: wrap the pinned workspace-tools publish binary.

The pinned `publish` binary performs the strict Git provenance preflight,
freshness checks against the release config, versioned `$HOME/Downloads` copy,
and SHA-256 output. This rule only assembles its runfiles: the release archives
under `releases/` and the Bazel target labels in `publish/targets.txt`.
"""

_RELEASES_PREFIX = "releases"
_TARGETS_RUNFILE = "publish/targets.txt"
_PUBLISH_TOOL = Label("//third_party/workspace-tools:publish")

def _target_label(label):
    text = str(label)
    if text.startswith("@@//"):
        return text[2:]
    return text

def _publish_impl(ctx):
    archives = ctx.files.archives
    root_symlinks = {}
    seen_basenames = {}

    for archive in archives:
        basename = archive.basename
        if basename in seen_basenames:
            fail("duplicate archive basename %r: %s and %s" % (
                basename,
                seen_basenames[basename],
                archive.path,
            ))
        seen_basenames[basename] = archive.path
        root_symlinks[_RELEASES_PREFIX + "/" + basename] = archive

    target_lines = []
    for target in ctx.attr.archives:
        target_lines.append(_target_label(target.label))
    target_manifest = ctx.actions.declare_file(ctx.label.name + "_targets.txt")
    ctx.actions.write(
        output = target_manifest,
        content = "\n".join(target_lines) + ("\n" if target_lines else ""),
    )
    root_symlinks[_TARGETS_RUNFILE] = target_manifest

    tool = ctx.attr._tool[DefaultInfo]
    executable = ctx.actions.declare_file(ctx.label.name)
    ctx.actions.symlink(
        output = executable,
        target_file = tool.files_to_run.executable,
        is_executable = True,
    )

    runfiles = ctx.runfiles(
        files = archives + [target_manifest] + tool.default_runfiles.files.to_list(),
        root_symlinks = root_symlinks,
    )
    return [DefaultInfo(
        executable = executable,
        runfiles = runfiles,
    )]

_publish = rule(
    implementation = _publish_impl,
    executable = True,
    attrs = {
        "_tool": attr.label(
            default = _PUBLISH_TOOL,
            executable = True,
            cfg = "target",
        ),
        "archives": attr.label_list(
            mandatory = True,
            allow_files = True,
        ),
    },
)

def publish(name, archives, **kwargs):
    """Create an executable publish target wrapping the pinned publish tool.

    Args:
        name: target name.
        archives: label_list of archive files to publish.
        **kwargs: forwarded to the underlying rule (e.g. visibility, tags).
    """
    _publish(
        name = name,
        archives = archives,
        **kwargs
    )
