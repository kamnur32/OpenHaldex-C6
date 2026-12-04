#!/usr/bin/env python3
"""Put what happened in a cloud build on the run as annotations.

Annotations show on the run's summary page and can be read through the Checks API,
so a failure can be diagnosed without opening (or having access to) the full log.

usage: STEPS_JSON='${{ toJSON(steps) }}' python3 tools/ci_report.py LOGDIR

Every step that has an id writes its output to LOGDIR/<id>.log. This prints one
notice with every step's outcome, then for each failed step its error lines and the
end of its log. A failed step without a log gets the end of every log there is.
"""
import json
import os
import re
import sys

ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
# compiler / linker / SCons / Python / git failures - specific enough to skip the many
# build lines that only name a file with "error" in it
INTERESTING = re.compile(r"\berror:|fatal error|undefined reference|\bError\b|\*\*\* |Traceback|"
                         r"[A-Za-z]+Error\b|FAILED|No such file|denied|not found|fatal:")
MAX_CHARS = 3500  # keep each annotation well under GitHub's limits


def esc(text):
    # workflow command data: % CR LF must be escaped
    return text.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")


def emit(level, title, lines):
    text = "\n".join(lines)
    if len(text) > MAX_CHARS:
        text = "...\n" + text[-MAX_CHARS:]
    title = title.replace("%", "%25").replace(",", "%2C").replace(":", "%3A")
    print(f"::{level} title={title}::{esc(text)}")


def read_log(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return [ANSI.sub("", l.rstrip("\n"))[:240] for l in f]
    except OSError:
        return None


def main():
    logdir = sys.argv[1] if len(sys.argv) > 1 else "logs"
    try:
        steps = json.loads(os.environ.get("STEPS_JSON") or "{}")
    except ValueError:
        steps = {}
    outcomes = {k: v.get("outcome", "?") for k, v in steps.items()}
    emit("notice", "Step outcomes", ["%s: %s" % kv for kv in outcomes.items()] or ["(no step ids)"])

    # a step that retried keeps its first attempt as <id>-first.log: say why it retried
    if os.path.isdir(logdir):
        for name in sorted(os.listdir(logdir)):
            if name.endswith("-first.log"):
                lines = read_log(os.path.join(logdir, name)) or []
                hits = [l for l in lines if INTERESTING.search(l)]
                emit("notice", name + " - why it retried", (hits[:15] or lines[-15:]))

    failed = [k for k, v in outcomes.items() if v == "failure"]
    reported = False
    for step in failed:
        lines = read_log(os.path.join(logdir, step + ".log"))
        if lines is None:
            continue
        hits = [l for l in lines if INTERESTING.search(l)]
        if hits:
            emit("error", step + " - error lines", hits[:25])
        emit("error", step + " - last lines", lines[-30:])
        reported = True
    if failed and not reported and os.path.isdir(logdir):
        for name in sorted(os.listdir(logdir)):
            lines = read_log(os.path.join(logdir, name)) or []
            emit("error", name + " - last lines", lines[-15:])


if __name__ == "__main__":
    main()
