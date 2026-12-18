"""Build provenance manifest rule backed by Bazel workspace status."""

def _build_info_impl(ctx):
    out = ctx.actions.declare_file(ctx.attr.out)
    ctx.actions.run(
        executable = ctx.executable._writer,
        arguments = [ctx.info_file.path, out.path],
        inputs = [ctx.info_file],
        outputs = [out],
        mnemonic = "BuildInfo",
        progress_message = "Generating %s" % out.path,
    )
    return [DefaultInfo(files = depset([out]))]

build_info = rule(
    implementation = _build_info_impl,
    attrs = {
        "out": attr.string(mandatory = True, doc = "Output manifest file name."),
        "_writer": attr.label(
            default = Label("//tools/build_info:build_info_writer"),
            executable = True,
            cfg = "exec",
        ),
    },
)
