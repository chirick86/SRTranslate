# SRTranslate

Portable Windows app for translating `.srt` subtitles with free and AI-powered translators.

Drop subtitle files into the window, choose the source and target languages and a chain of
translators, and press **Run**. Each file is translated block by block and saved next to the
original (or into a folder of your choice) as `<name>.<lang>.<translator>.srt`.

## Features

- **Six translators**:
  - **Google** (free Google Translate, no API key needed; the default)
  - **DeepL**
  - **OpenAI GPT**
  - **Anthropic Claude**
  - **Google Gemini**
  - **Custom**: any OpenAI-compatible aggregator, such as aitunnel.ru or airouter.io
- **Fallback chain**: up to three agents in priority order. When one fails or runs out of keys,
  the next one takes over.
- **API key rotation**: give one key, or a text file with one key per line. On auth or quota
  errors the next key is used automatically.
- **Retries** on server errors, with a configurable delay and retry count.
- **Structure-safe translation**: subtitles are sent in blocks. If a model returns the wrong
  number of lines, the block is split in half and retried until the line count matches.
  Multi-line (dialogue) subtitles keep their line breaks.
- **Editable prompt** for the AI translators, and a **Model** dropdown filled from each provider's
  model list.
- **Batch processing**: run files one after another, or several in parallel.
- **Fully portable**: one folder with no Python and no installer. Settings live in
  `settings.ini` next to the exe.
- Light and dark themes that follow Windows, including the accent color.
- **Command-line mode**: `SRTranslate.exe a.srt b.srt` translates the given files in the
  console, with the same `settings.ini` and key files as the GUI, and exits with code 0 on
  success or 1 on failure. Run it from a terminal, or drop files onto the exe in Explorer.
  A terminal doesn't wait for the GUI exe to finish; for a waiting call (e.g. in a batch
  file) use `start /wait SRTranslate.exe a.srt` or `resources\py_scripts\SRTranslate.exe a.srt`.

## Download

Get the latest `SRTranslate-<version>-win-x64.zip` from the
[Releases](https://github.com/chirick86/SRTranslate/releases) page. Unzip it anywhere and run
`SRTranslate.exe`.

Requirements: Windows 10 (1903+) or Windows 11, x64.

## Usage

1. Start `SRTranslate.exe` and drag one or more `.srt` files into the file list.
2. Pick the source language (or **Auto**) and the target language.
3. Open the settings drawer (gear button) and choose the agents, models and API keys. The free
   **Google** translator works without any key.
4. Press **Run**. Progress is shown per file, and the console panel shows detailed status.

The output file name is `<original name>.<target lang>.<translator>.srt`, for example
`Movie.ru.gemini.srt`.

### API keys

For every translator except Google, the key field accepts either:

- the API key itself, or
- a path (relative to the exe folder, or absolute) to a text file with **one key per line**.
  Blank lines and lines starting with `#` are ignored.

Where to get keys: [DeepL](https://www.deepl.com/pro-api),
[OpenAI](https://platform.openai.com/api-keys),
[Anthropic](https://console.anthropic.com/settings/keys),
[Google AI Studio (Gemini)](https://aistudio.google.com/apikey).

Your keys stay in `settings.ini` and in your key files on your machine. Keep them out of
anything you share.

### settings.ini

The app creates `settings.ini` next to the exe on first launch and keeps it up to date from the
UI. The main sections are:

| Section      | Keys                                                                        |
|--------------|-----------------------------------------------------------------------------|
| `[SETTINGS]` | `block_size`, `source_lang`, `target_lang`, `agent1..3`, `output_folder`    |
| `[SYSTEM]`   | `retry_delay`, `max_retries`, `logfile`, `logsize`                          |
| `[MODELS]`   | `gemini`, `gpt`, `claude`, `deepl`, `custom`: the model per translator      |
| `[KEYS]`     | `<translator>_api`: a key or a key-list file                                |
| `[CUSTOM]`   | `url`: base URL of the OpenAI-compatible endpoint                           |
| `[PROMPT]`   | `prompt`: the editable role part of the AI prompt                           |

Debug logs (`logs/`) are written next to the exe when `logfile` is set. They include raw API
responses, which helps when you diagnose a provider error.

## Building from source

Prerequisites:

- Visual Studio 2022 (or newer) with the **Desktop development with C++** workload
- CMake 3.20+
- [vcpkg](https://github.com/microsoft/vcpkg). Set `VCPKG_ROOT`, or install it with Scoop
  (`scoop install vcpkg`).
- Python 3.10+, available as the `py` launcher (or set `PYTHON_EXE`)

Build the portable app:

```cmd
build.cmd
```

The build:

1. installs static wxWidgets through vcpkg (only the first build downloads it),
2. compiles `SRTranslate.exe`,
3. packages the Python translators with PyInstaller.

The result is `builds\SRTranslate\`, which you can zip and copy to any machine.

Optional environment variables:

| Variable            | Default                                 | Purpose                                 |
|---------------------|-----------------------------------------|-----------------------------------------|
| `VCPKG_ROOT`        | `%USERPROFILE%\scoop\apps\vcpkg\current` | vcpkg location                          |
| `C_FORMS_GENERATOR` | `Visual Studio 17 2022`                 | CMake generator, e.g. `Visual Studio 18 2026` |
| `PYTHON_EXE`        | `py`                                    | Python used to create the build venv    |

After the first full build, `quick-build.cmd` rebuilds only the C++ part.

### Running the translator without the GUI

```cmd
cd src\.SRTranslate\py_scripts\SRTranslate
py -m pip install -r requirements.txt
py SRTranslate.py movie.srt
```

The script reads `settings.ini` from the current folder and creates a default one if it is missing.
The packaged script (`resources\py_scripts\SRTranslate.exe` in the portable folder) always uses
the app folder instead, whatever the current folder is.

## Project layout

```
src/SRTranslate.cpp                          GUI (wxWidgets, single file)
src/app.rc.in                                icon resource template
src/.SRTranslate/py_scripts/SRTranslate/     translation engine (Python)
    SRTranslate.py                           main script: blocks, validation, fallback
    *Translate.py                            one module per translator backend
    list_*_models.py                         model-list helpers used by the GUI
icons/SRTranslate.ico                        app icon
build.cmd, quick-build.cmd                   build entry points
build-python-apps.ps1                        PyInstaller packaging
build-portable-tools.ps1                     external-tool packaging (unused by this app)
.github/workflows/                           CI and release automation
```

## Releasing

1. Bump the version in `src/SRTranslate.cpp` (`kAppVersion`) and in
   `src/.SRTranslate/py_scripts/SRTranslate/SRTranslate.py` (`VERSION`), using the `yy.m.d` format.
2. Update `CHANGELOG.md`.
3. Tag and push the version:

   ```cmd
   git tag v26.12.8
   git push origin v26.12.8
   ```

The **Release** workflow checks that the tag matches both version constants, builds the portable
app on a Windows runner, zips `builds\SRTranslate\` and publishes a GitHub release with the zip
and its SHA-256 checksum. You can also start it manually from the Actions tab. A manual run only
uploads the zip as a workflow artifact and doesn't publish a release.

## License

[MIT](LICENSE)
