#!/usr/bin/env python3
"""On-box log collector streamed to stackctl over ssh (CONTRACT §6).

Reads a declarative JSON source spec from ``STACKCTL_LOG_SPEC_B64`` (standard
base64; empty/absent selects the built-in generic discovery spec) and the total
byte cap from ``STACKCTL_LOG_MAX_BYTES``. Emits framed UTF-8 text on stdout;
stderr carries diagnostics only and never the spec (which may hold secrets).

Exit codes: 0 ran (even if sources failed), 2 invalid spec/unknown type,
4 no sources. Every source failure is isolated: it emits an error marker and
the remaining sources still run.
"""

import base64
import glob
import json
import os
import select
import subprocess
import sys
import time
import urllib.request

DEFAULT_MAX_BYTES = 536870912

DEFAULT_SPEC = {
    "sources": [
        {
            "type": "journal",
            "unit": "",
            "priority": "warning",
            "header": "journal:warn+",
        },
        {
            "type": "files",
            "globs": [
                "/mnt/nvme/logs/*.log",
                "/var/log/cloud-init-output.log",
                "/var/log/messages",
                "/var/log/syslog",
            ],
        },
    ]
}

KNOWN_TYPES = {"journal", "files", "http", "command"}

CHUNK = 65536


class Truncated(Exception):
    """Raised once the byte cap is reached and the cap marker is emitted."""


class Emitter:
    def __init__(self, cap):
        self.cap = cap
        self.total = 0
        self.at_line_start = True

    def _write_raw(self, data):
        if not data:
            return
        sys.stdout.buffer.write(data)
        self.total += len(data)
        self.at_line_start = data.endswith(b"\n")

    def write(self, data):
        if not data:
            return
        if self.total + len(data) > self.cap:
            self._write_raw(("=== truncated at %d bytes ===\n" % self.cap).encode())
            sys.stdout.buffer.flush()
            raise Truncated()
        self._write_raw(data)

    def header(self, text):
        if not self.at_line_start:
            self.write(b"\n")
        self.write(("=== %s ===\n" % text).encode())

    def flush(self):
        sys.stdout.buffer.flush()


def emit_error(emitter, header, message):
    text = " ".join(str(message).split())
    emitter.header("%s (error: %s)" % (header, text))


def stream_file(emitter, path):
    with open(path, "rb") as handle:
        while True:
            chunk = handle.read(CHUNK)
            if not chunk:
                break
            emitter.write(chunk)


def run_journal(emitter, source):
    unit = source.get("unit") or ""
    priority = source.get("priority") or ""
    header = source.get("header") or ("journal:%s" % unit if unit else "journal")
    argv = ["journalctl", "-o", "short-iso", "--no-pager"]
    if unit:
        argv += ["-u", str(unit)]
    if priority:
        argv += ["-p", str(priority)]
    extra = source.get("extra_args") or []
    if isinstance(extra, list):
        argv += [str(item) for item in extra]
    emitter.header(header)
    try:
        proc = subprocess.Popen(argv, stdout=subprocess.PIPE)
    except OSError as error:
        emit_error(emitter, header, error)
        return
    try:
        while True:
            chunk = proc.stdout.read(CHUNK)
            if not chunk:
                break
            emitter.write(chunk)
    finally:
        proc.stdout.close()
        proc.wait()


def run_files(emitter, source):
    globs = source.get("globs") or []
    if not isinstance(globs, list):
        return
    for pattern in globs:
        pattern = str(pattern)
        matches = sorted(path for path in glob.glob(pattern) if os.path.isfile(path))
        if not matches:
            emitter.header("%s (missing)" % pattern)
            continue
        for path in matches:
            emitter.header(path)
            try:
                stream_file(emitter, path)
            except OSError as error:
                emit_error(emitter, path, error)


def run_http(emitter, source):
    url = str(source.get("url") or "")
    header = source.get("header") or url
    timeout = source.get("timeout") or 5
    emitter.header(header)
    if not url:
        emit_error(emitter, header, "no url")
        return
    try:
        with urllib.request.urlopen(url, timeout=timeout) as response:
            while True:
                chunk = response.read(CHUNK)
                if not chunk:
                    break
                emitter.write(chunk)
    except Exception as error:  # urllib raises a broad family; isolate per source.
        emit_error(emitter, header, error)


def run_command(emitter, source):
    command = str(source.get("command") or "")
    header = source.get("header") or command
    timeout = source.get("timeout") or 10
    emitter.header(header)
    if not command:
        emit_error(emitter, header, "no command")
        return
    try:
        proc = subprocess.Popen(
            command, shell=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL
        )
    except OSError as error:
        emit_error(emitter, header, error)
        return
    deadline = time.monotonic() + float(timeout)
    try:
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                proc.kill()
                emit_error(emitter, header, "timeout")
                break
            ready, _, _ = select.select([proc.stdout], [], [], remaining)
            if not ready:
                proc.kill()
                emit_error(emitter, header, "timeout")
                break
            chunk = os.read(proc.stdout.fileno(), CHUNK)
            if not chunk:
                break
            emitter.write(chunk)
    finally:
        proc.stdout.close()
        proc.wait()


RUNNERS = {
    "journal": run_journal,
    "files": run_files,
    "http": run_http,
    "command": run_command,
}


def load_spec():
    encoded = os.environ.get("STACKCTL_LOG_SPEC_B64", "").strip()
    if not encoded:
        return DEFAULT_SPEC
    raw = base64.b64decode(encoded, validate=True)
    return json.loads(raw.decode("utf-8"))


def byte_cap():
    raw = os.environ.get("STACKCTL_LOG_MAX_BYTES", "").strip()
    if not raw:
        return DEFAULT_MAX_BYTES
    value = int(raw, 10)
    return value if value > 0 else DEFAULT_MAX_BYTES


def main():
    try:
        spec = load_spec()
        cap = byte_cap()
    except (ValueError, json.JSONDecodeError, UnicodeDecodeError) as error:
        print("collector: invalid spec: %s" % type(error).__name__, file=sys.stderr)
        return 2
    if not isinstance(spec, dict):
        print("collector: invalid spec: not an object", file=sys.stderr)
        return 2
    sources = spec.get("sources")
    if not isinstance(sources, list):
        print("collector: invalid spec: sources missing", file=sys.stderr)
        return 2
    for source in sources:
        if not isinstance(source, dict) or source.get("type") not in KNOWN_TYPES:
            print("collector: invalid spec: unknown type", file=sys.stderr)
            return 2
    if not sources:
        return 4
    emitter = Emitter(cap)
    try:
        for source in sources:
            RUNNERS[source["type"]](emitter, source)
    except Truncated:
        return 0
    emitter.flush()
    return 0


if __name__ == "__main__":
    sys.exit(main())
