# PyInstaller runtime hook, wired into every packaged script via --runtime-hook in
# build-python-apps.ps1 -- the same way python-app.manifest is wired in via --manifest, so
# no individual script needs to know this exists.
#
# Why: C_FORMS always launches a script with its stdout/stderr redirected to a pipe (see
# CLAUDE.md). CPython only line-buffers stdout when it's a real terminal; against a pipe it
# switches to full buffering, so plain print() calls sit in an internal buffer and only
# reach the form's console panel once that buffer fills or the process exits -- a script
# that runs for a while looks completely frozen even while it's actively printing, and
# every line shows up at once right at the end. Confirmed via build-python-apps.ps1's own
# `--runtime-hook` support: this is the generalized, per-script-change-free fix, the same
# shape as pitfall #4 in known-pitfalls.md (which ruled out a PYTHONUNBUFFERED env var --
# PyInstaller's bootloader ignores PYTHON*-prefixed variables outright).
import sys

for _stream in (sys.stdout, sys.stderr):
    if _stream is not None and hasattr(_stream, "reconfigure"):
        _stream.reconfigure(line_buffering=True)
