# Changelog

Versions follow the `yy.m.d` scheme used by the app itself (`kAppVersion` in
`src/SRTranslate.cpp`, `VERSION` in `SRTranslate.py`). Release tags are `v<version>`.

## [26.12.9] - 2026-12-08

- Command-line mode without a terminal (files dropped onto the exe, a shortcut): the translator
  now opens in the default terminal app (e.g. Windows Terminal), the same as running
  `resources\py_scripts\SRTranslate.exe` directly, instead of a legacy console window.

## [26.12.8] - 2026-12-08

- Command-line mode: `SRTranslate.exe <files>` translates the files in the console without
  opening the window and returns the translator's exit code.
- The packaged script (`resources\py_scripts\SRTranslate.exe`) now uses the app folder's
  `settings.ini`, key files and `logs\` when called from any other folder.

## [26.12.2] - 2026-12-02

First public release.

- Portable Windows desktop app: drag `.srt` files in, pick a translator chain, translate.
- Translators: Google Translate (free, no key), DeepL, OpenAI GPT, Anthropic Claude,
  Google Gemini, and any OpenAI-compatible aggregator (`CUSTOM`).
- Up to three agents in priority order with automatic fallback, API-key rotation
  (one key or a key-list file per translator), and retries on server errors.
- Block-based translation with automatic block splitting when a model returns
  the wrong number of lines.
- Editable role prompt for the AI translators, optional output folder,
  sequential or parallel processing of multiple files.
- Light/dark theme that follows Windows, including the accent color.
