# CLAUDE.md

Guidance for Claude Code when working in this repository.

## What this is

SRTranslate is a portable Windows desktop app that translates `.srt` subtitle files.

- `src/SRTranslate.cpp` -- the whole wxWidgets/C++ GUI (one file, one `MainFrame`). It was forked
  from the C_FORMS template shell (generic script runner with custom-painted, themed controls).
- `src/.SRTranslate/py_scripts/SRTranslate/` -- the translation engine in Python:
  `SRTranslate.py` (block splitting, validation, key rotation, agent fallback) plus one
  `*Translate.py` module per backend and `list_*_models.py` helpers the GUI calls to fill its
  Model dropdown. All HTTP goes through `requests`; no vendor SDKs.
- The build packages every `.py` with PyInstaller into `builds\SRTranslate\resources\py_scripts\`,
  so the portable folder needs no Python on the target machine.

## Build

`build.cmd` (full portable build) and `quick-build.cmd` (C++ only). Prerequisites and the release
workflow are described in `README.md`. CI: `.github/workflows/ci.yml` (Python checks) and
`.github/workflows/release.yml` (tag `v<version>` -> portable zip on a GitHub release).

## Rules

- All code, comments, messages and docs are in English.
- The GUI and the script share one `settings.ini` next to the exe: the script runs with the exe's
  folder as its cwd. Keep `kDefaultPrompt` (C++) and `DEFAULT_PROMPT` (Python) in sync, and
  `kAppVersion` (C++) and `VERSION` (Python) too -- the release workflow checks the latter pair
  against the tag.
- Never commit API keys: `*_keys.txt` and `logs/` are git-ignored.
- Prefer simple solutions and avoid new dependencies -- each one must be vendored into the
  portable build.
- Generic-shell fixes (process I/O, painting, theming, build scripts) should be ported back to
  the C_FORMS template (`src/template.cpp` there) and vice versa.
