#!/usr/bin/env python3
"""Turn a failed build log into GitHub annotations.

Annotations show on the run's summary page and can be read through the Checks API,
so a failure can be diagnosed without opening (or having access to) the full log.

usage: python3 tools/ci_report.py LOGFILE [TITLE]
"""
import re
import sys

ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
INTERESTING = re.compile(r"error|undefined reference|fatal|FAILED|No such file|not found|Traceback|Exception",
                         re.IGNORECASE)


def esc(text):
    # workflow command data: % CR LF must be escaped
    return text.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")


def main():
    path = sys.argv[1]
    title = sys.argv[2] if len(sys.argv) > 2 else path
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            lines = [ANSI.sub("", l.rstrip("\n"))[:300] for l in f]
    except OSError as e:
        print(f"::warning title=No log::{esc(str(e))}")
        return
    hits = [l for l in lines if INTERESTING.search(l)]
    if hits:
        # the first ones are usually the cause; the rest repeat it
        print(f"::error title={title} - error lines::{esc(chr(10).join(hits[:40]))}")
    print(f"::error title={title} - last lines::{esc(chr(10).join(lines[-50:]))}")


if __name__ == "__main__":
    main()
