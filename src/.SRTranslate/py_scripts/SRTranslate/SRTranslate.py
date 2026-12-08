import sys
import os
import re
import configparser
import datetime
import io
import time
from DeeplTranslate import Translate as TranslateDeepl
from GPTTranslate import Translate as TranslateGPT
from ClaudeTranslate import Translate as TranslateClaude
from GeminiTranslate import Translate as TranslateGemini
from GoogleTranslate import Translate as TranslateGoogle
from CustomTranslate import Translate as TranslateCustom
from FakeTranslate import Translate as FakeTranslate
import math

'''TODO:
- build a single translator registry together with its keys
- add more models
- for GEMINI, support several models at once (pro, flash, flash-lite)

BASE LOGIC:
- Read the INI config
- Read the subtitle file
- Reset the key index and the model index
- Split into blocks of block_size
- Pass each block to the translator
- Inspect the response for errors
    - 200 OK - if the line count doesn't match, split the block and translate recursively
    - 400-499 - client error - rotate keys (advance the key index), reset the retry counter
    - 500-599 - server error - wait retry_delay and retry (up to max_retries)
    - once max_retries is reached - switch model (advance the model index), reset retries and key index
- Assemble the translated blocks into the output file

EMOJI:
✨ 🌐 🔑 🧩 🗂️ ✓ ✗ ⚠️ 🔄 🔁
📄✅✔️✖️❌⏳✓✗
'''


VERSION = "26.12.2"  # yy.m.d
TEST = False  # Test mode (uses FakeTranslate)

# Default user-editable (role) part of the prompt -- [PROMPT]/prompt in settings.ini,
# edited by the user in the form (the form's Reset button restores this same text -- keep it
# in sync with kDefaultPrompt in SRTranslate.cpp). The non-editable technical part
# (STRICT RULES, line count, ␤ markers) stays hardcoded in each translator.
DEFAULT_PROMPT = "You are a professional subtitle translator. Translate faithfully without censoring."

# Translators that receive the prompt. DeepL treats promt as formality ('more'/'less'),
# Google has no prompts at all -- neither of them gets it.
PROMPT_TRANSLATORS = ('gemini', 'gpt', 'claude', 'custom')


def unescape_wx_value(value):
    """Undo wxFileConfig escaping (the form writes settings.ini through it):
    the value may be quoted, newlines are stored as \\n and backslashes as \\\\."""
    value = value.strip()
    if len(value) >= 2 and value[0] == '"' and value[-1] == '"':
        value = value[1:-1]
    escapes = {'n': '\n', 'r': '\r', 't': '\t', '\\': '\\', '"': '"'}
    result = []
    i = 0
    while i < len(value):
        ch = value[i]
        if ch == '\\' and i + 1 < len(value) and value[i + 1] in escapes:
            result.append(escapes[value[i + 1]])
            i += 2
            continue
        result.append(ch)
        i += 1
    return ''.join(result)


def load_config():
    """Load the configuration from the INI file into module-level globals."""

    global retry_delay, max_retries, logfile, logsize
    global block_size, source_lang, target_lang, output_folder
    global translators_list, translators, translator
    global max_depth, depth
    global model_gemini, model_gpt, model_claude, model_deepl, model_custom, custom_url
    global status_display
    global newline_marker
    global NEWLINE_MARKERS, LOGS_DIR
    global user_prompt

    NEWLINE_MARKERS = {
        'deepl': '<br>',      # HTML tag - DeepL preserves it well
        'gemini': ' ␤ ',     # Unicode symbol with spaces - works best with Gemini
        'gpt': ' /// '        # Triple slash - GPT preserves it well
    }

    LOGS_DIR = 'logs'

    # Force UTF-8 on the Windows console (so Unicode symbols display correctly)
    if sys.stdout.encoding != 'utf-8':
        sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding='utf-8')
        sys.stderr = io.TextIOWrapper(sys.stderr.buffer, encoding='utf-8')

    status_display = StatusDisplay()

    ini_file = "settings.ini"
    if not os.path.exists(ini_file):
        generate_default_config(ini_file)

    config = configparser.ConfigParser()
    config.read(ini_file, encoding='utf-8')

    # === SYSTEM ===
    # retry_delay
    rd_str = config.get('SYSTEM', 'retry_delay', fallback=None)
    if rd_str is not None:
        try:
            rd = int(rd_str)
            if rd > 0:
                retry_delay = rd
        except ValueError:
            pass

    # max_retries
    mr_str = config.get('SYSTEM', 'max_retries', fallback=None)
    if mr_str is not None:
        try:
            mr = int(mr_str)
            if mr > 0:
                max_retries = mr
        except ValueError:
            pass

    # logfile
    logfile = config.get('SYSTEM', 'logfile', fallback='').strip()
    if logfile and not os.path.exists(LOGS_DIR):
        os.makedirs(LOGS_DIR)

    # logsize
    logsize_str = config.get('SYSTEM', 'logsize', fallback=None)
    if logsize_str is not None:
        try:
            logsize = int(logsize_str)
            if logsize <= 0:
                logsize = None
        except ValueError:
            logsize = None

    # === SETTINGS ===
    # block_size
    try:
        block_size = config.getint('SETTINGS', 'block_size', fallback=100)
        if block_size < 1:
            block_size = 100
    except Exception:
        block_size = 100

    # Maximum recursion depth -- derived right after block_size
    max_depth = math.ceil(math.log2(block_size))

    # source_lang
    source_lang = config.get(
        'SETTINGS', 'source_lang', fallback='').strip()
    if not source_lang or source_lang.upper() in ('NONE', 'AUTO'):
        source_lang = None
    else:
        source_lang = source_lang

    # target_lang
    target_lang = config.get('SETTINGS', 'target_lang', fallback='RU')

    # output_folder - when set (the form writes it only while the "output folder" checkbox
    # is on in its settings, see SRTranslate.cpp), translated files go there instead of the
    # source file's folder; the path may be relative (to the translated file's folder, not to
    # cwd - each file in one run can live elsewhere) or absolute - see translate_file().
    output_folder = config.get('SETTINGS', 'output_folder', fallback='').strip()

    # Agents (translators) in priority order: agent1, agent2, agent3, ...
    # agent1 is the primary one, the rest are fallbacks (used when agent1 fails or runs out of keys)
    agent_option = re.compile(r'^agent(\d+)$')
    agents = []  # list of (index, translator_name)
    for option in config.options('SETTINGS'):
        m = agent_option.match(option)
        if m:
            name = config.get('SETTINGS', option, fallback='').strip().lower()
            if name:
                agents.append((int(m.group(1)), name))
    agents.sort(key=lambda pair: pair[0])

    translators_list = [name for _, name in agents]
    translator = translators_list[0] if translators_list else None

    # === MODELS ===
    model_gemini = config.get(
        'MODELS', 'gemini', fallback='gemini-flash-latest')
    model_gpt = config.get('MODELS', 'gpt', fallback='gpt-4o-mini')
    model_claude = config.get('MODELS', 'claude', fallback='claude-opus-5-5')
    model_deepl = config.get('MODELS', 'deepl', fallback='deepl')
    model_custom = config.get('MODELS', 'custom', fallback='')

    # === CUSTOM ===
    # Endpoint base URL for the 'custom' translator -- any OpenAI-compatible AI aggregator
    # (aitunnel.ru by default, or e.g. airouter.io) -- see CustomTranslate.py.
    custom_url = config.get(
        'CUSTOM', 'url', fallback='https://api.aitunnel.ru/v1').strip()

    # === PROMPT ===
    # User-editable role part of the prompt. Key missing -> DEFAULT_PROMPT; key present but
    # empty -> the user removed the role on purpose, so only the technical part is sent.
    # raw=True so a '%' in free text doesn't break configparser interpolation.
    if config.has_option('PROMPT', 'prompt'):
        user_prompt = unescape_wx_value(config.get('PROMPT', 'prompt', raw=True)).strip()
    else:
        user_prompt = DEFAULT_PROMPT

    # === KEYS ===
    # <translator>_api - key for the matching translator (gpt_api, claude_api, gemini_api, deepl_api).
    # The value is either the API key itself or a path (relative or absolute, with a drive
    # letter) to a text file listing keys (one per line) - see resolve_api_keys().
    api_values = {}
    if config.has_section('KEYS'):
        api_option = re.compile(r'^(\w+)_api$')
        for option in config.options('KEYS'):
            m = api_option.match(option)
            if m:
                api_values[m.group(1)] = config.get('KEYS', option, fallback='')

    # Templates for the known translators
    translator_templates = {
        'deepl': {'func': TranslateDeepl, 'model': model_deepl,
                  'error_prefix': 'ERROR_DEEPL', 'extra_params': {}},
        'gemini': {'func': TranslateGemini, 'model': model_gemini,
                   'error_prefix': 'ERROR_GEMINI', 'extra_params': {'debug_suffix': ""}},
        'gpt': {'func': TranslateGPT, 'model': model_gpt,
                'error_prefix': 'ERROR_GPT', 'extra_params': {}},
        # Anthropic Claude (Messages API) -- see ClaudeTranslate.py.
        'claude': {'func': TranslateClaude, 'model': model_claude,
                   'error_prefix': 'ERROR_CLAUDE', 'extra_params': {'debug_suffix': ""}},
        # Free Google Translate: no API key and no model choice (see below --
        # 'keys' gets a placeholder rather than going through resolve_api_keys()).
        'google': {'func': TranslateGoogle, 'model': 'google',
                   'error_prefix': 'ERROR_GOOGLE', 'extra_params': {'debug_suffix': ""}},
        # Any OpenAI-compatible AI aggregator (aitunnel.ru by default, or airouter.io
        # etc.) -- model and base_url are user-defined, see CustomTranslate.py.
        'custom': {'func': TranslateCustom, 'model': model_custom,
                   'error_prefix': 'ERROR_CUSTOM', 'extra_params': {'debug_suffix': "", 'base_url': custom_url}},
    }

    # Configuration for the translators listed in agent1, agent2, ... (in that order)
    translators = {}
    for _, name in agents:
        if name not in translator_templates or name in translators:
            continue
        template = dict(translator_templates[name])
        if name == 'google':
            # GoogleTranslate needs no key - the placeholder only keeps translate_block()
            # from skipping this translator as "has no keys".
            template['keys'] = ['no-key-required']
        else:
            template['keys'] = resolve_api_keys(api_values.get(name, ''))
        translators[name] = template

    newline_marker = ' ␤ '  # Default for Gemini and the other models

    if TEST:
        # Test mode - replace the translator functions with FakeTranslate
        for tr in translators:
            translators[tr]['func'] = FakeTranslate

    status_display.update(
        source_lang=source_lang if source_lang else "Auto",
        progress="")


def generate_default_config(ini_file):
    # Create an INI file with the default settings.
    default_config = """[SETTINGS]
block_size	= 100
source_lang = None
target_lang = RU
agent1 = GOOGLE
agent2 = GPT
agent3 = DEEPL
# priority order: agent1 is the primary translator, the following ones are fallbacks
# GOOGLE (free Google Translate) is the default first agent because it needs no API key --
# unlike GEMINI/GPT/CLAUDE/DEEPL, where the very first translation attempt fails until
# keys are configured
# leave output_folder empty to write translated files next to each input file
output_folder =

[SYSTEM]
# leave logfile empty to disable logging
logfile		= main_log.log
logsize		= 10000000
retry_delay = 15
max_retries = 5

[MODELS]
gemini	= gemini-flash-latest
gpt		= gpt-4o-mini
claude	= claude-opus-5-5
deepl	= deepl
# custom - model at any AI aggregator (agent1/2/3 = CUSTOM), see the [CUSTOM] section below.
# For aitunnel.ru, e.g.: deepseek-v4-pro, gpt-4o-mini, claude-sonnet-4.6, auto, ...
custom	=

[KEYS]
# Either the API key itself, or a text file listing keys (one per line).
# The file path may be relative or absolute (with a drive letter).
gemini_api	= GEMINI_keys.txt
gpt_api		= GPT_keys.txt
claude_api	= CLAUDE_keys.txt
deepl_api	= DEEPL_keys.txt
custom_api	= CUSTOM_keys.txt

[CUSTOM]
# Base URL of any OpenAI-compatible AI aggregator for the CUSTOM translator.
# Defaults to aitunnel.ru; another example: https://api.airouter.io/v1
url = https://api.aitunnel.ru/v1

[PROMPT]
# User-editable (role) part of the prompt for GEMINI/GPT/CLAUDE/CUSTOM, prepended to the
# hardcoded technical rules. Write a line break as \\n.
prompt = """ + DEFAULT_PROMPT + """
"""
    try:
        with open(ini_file, 'w', encoding='utf-8') as f:
            f.write(default_config)
        print(f"✓ Created a default configuration file: {ini_file}")
        print("  Edit it and put your API keys into the key files.")
    except Exception as e:
        raise RuntimeError(f"Failed to create the configuration file: {e}")


class StatusDisplay:
    """Compact status display with a fixed set of lines"""

    def __init__(self):
        self.translator = ""
        self.source_lang = ""
        self.progress = ""
        self.batch_count = 0
        self.batch_info = ""
        self.error_info = ""
        # self.initialized = False

        # Enable VT100 processing on Windows
        if os.name == 'nt':
            import ctypes
            kernel32 = ctypes.windll.kernel32
            kernel32.SetConsoleMode(kernel32.GetStdHandle(-11), 7)

    def update(self, batch_count=None, translator=None, source_lang=None,
               progress=None, key_display=None, error_info=None, batch_info=None):
        """Redraw the status on screen"""
        if batch_count is not None:
            self.batch_count = batch_count
        if batch_info:
            self.batch_info = batch_info
        if translator:
            self.translator = translator
        if source_lang:
            self.source_lang = source_lang
        if progress is not None:
            self.progress = progress
        if key_display is not None:
            self.key_display = key_display
        if error_info is not None:
            self.error_info = error_info

        # Build the lines
        lines = []

        # Line 1: model
        lines.append(
            f"✨ {self.translator.upper()}" if self.translator else "")

        # Line 2: key (right after the model)
        if getattr(self, 'key_display', None):
            lines.append(
                f"🔑 {self.key_display[0:4]}***{self.key_display[-4:]}")
        else:
            lines.append("")  # Empty line to keep the layout stable

        # Line 3: languages
        lines.append(
            f"🌐 {self.source_lang} ➨  {target_lang}")

        # Line 4: batch info
        lines.append(f"🗂️ {self.batch_count}")

        # Line 5: files
        lines.extend(self.batch_info if self.batch_info else [""])

        # Line 6: progress
        lines.append(self.progress if self.progress else "")

        # Line 7: error info (if any)
        if getattr(self, 'error_info', None):
            lines.append(self.error_info)

        sys.stdout.write('\033[H')  # Cursor to the top of the screen
        # sys.stdout.write('\033[J')  # Clear from the cursor to the end of the screen
        for line in lines:
            sys.stdout.write('\033[2K')  # Clear the line
            print(line)

        # sys.stdout.flush() # Refresh the screen


def _log_write(text):
    """Helper that appends to the log (if logging is enabled)"""
    if logfile:
        filepath = os.path.join(LOGS_DIR, logfile)
        with open(filepath, 'a', encoding='utf-8') as f:
            f.write(text)


def log_file_header(filepath, total_subs):
    """Write a header for a new file into the log. Deletes the log once it exceeds logsize."""
    if not logfile:
        return

    # Check the size and delete the log when over the limit
    if os.path.exists(logfile) and logsize and os.path.getsize(logfile) > logsize:
        print(f"  ℹ Log file exceeded its size limit. Deleting...")
        os.remove(logfile)

    timestamp = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    marker_info = f" | Separator: '{newline_marker}'" if newline_marker else ""
    msg = f"[{timestamp}] SRTranslate v{VERSION} | {translator.upper()} | File: {os.path.basename(filepath)} | Subtitles: {total_subs}{marker_info}"
    separator = "=" * len(msg)
    _log_write(
        f"\n{separator}\n{msg}\n{separator}\n")


def log_translation(block_num, status, expected_lines=None, actual_lines=None,
                    error_msg=None, error_detail=None):
    """Log one line per block; details only on errors"""

    indent = "  "  # two-space indent
    messages = {
        'SUCCESS': f"Block #{block_num}: ✓ Success ({actual_lines}/{expected_lines})\n",
        'ERROR_COUNT': f"Block #{block_num}: ✗ Returned {actual_lines} lines instead of {expected_lines}\n",
        'ERROR_API': f"Block #{block_num}: ✗ {error_msg}\n",
        'ERROR_VALIDATION': f"Block #{block_num}: ✗ Validation error - {error_msg}\n"
    }

    msg = messages.get(status, "")
    if error_detail:
        msg += f"  {'API response' if status == 'ERROR_API' else 'Details'}: {error_detail}\n"
    status_display.update(error_info=msg.strip())
    _log_write(indent + msg)


def log_block_split(block_num, reason, original_size, part1_size, part2_size, depth):
    """Log a block being split into sub-blocks"""
    reason_text = {
        'count_mismatch': 'Line count mismatch',
        'prohibited_content': 'PROHIBITED_CONTENT (Gemini)',
        'depth_limit': 'Depth limit reached'
    }.get(reason, reason)

    indent = "  " * depth
    _log_write(f"{indent}🔄 Block #{block_num} is being split: {reason_text}\n{indent}   Size: {original_size} → {part1_size} + {part2_size} (depth {depth})\n")


def log_retry(block_num, attempt, reason):
    """Log a retry of a block translation"""
    _log_write(
        f"  🔁 Block #{block_num}: Retry #{attempt} ({reason})\n")


def load_keys_from_file(filename):
    """Read keys from a file (one key per line; blank lines and comments are skipped)."""
    if not os.path.exists(filename):
        return []

    keys = []
    try:
        with open(filename, 'r', encoding='utf-8') as f:
            for line in f:
                line = line.strip()
                # Skip blank lines and comments
                if line and not line.startswith('#'):
                    keys.append(line)
    except Exception as e:
        print(f"Error reading keys from {filename}: {e}")

    return keys


def resolve_api_keys(value):
    """Interpret a [KEYS] value as one of:
    - a path to a text file listing keys (one key per line) - relative or absolute,
      with a drive letter - if such a file exists;
    - the API key itself, given explicitly - otherwise.
    """
    if value is None:
        return []
    value = value.strip()
    if not value:
        return []
    if os.path.isfile(value):
        return load_keys_from_file(value)
    return [value]


def parse_srt(content):
    """
    Parse SRT content and return a list of subtitles.
    Each subtitle is a dict with the keys: number, timing, text
    """
    subtitles = []

    # Split into blocks on blank lines
    blocks = re.split(r'\n\s*\n', content.strip())

    for block in blocks:
        if not block.strip():
            continue

        lines = block.strip().split('\n')

        if len(lines) < 3:
            continue

        # First line - the number
        number = lines[0].strip()

        # Second line - the timing
        timing = lines[1].strip()

        # The remaining lines - the subtitle text
        text = '\n'.join(lines[2:])

        subtitles.append({
            'number': number,
            'timing': timing,
            'text': text
        })

    return subtitles


def create_block_text(block_text):
    """Join subtitles into one text. Multi-line subtitles (dialogue) keep their structure via the marker."""
    return '\n'.join(sub['text'].replace('\n', newline_marker).strip() for sub in block_text)


def split_translated_block(translated_text):
    """Split translated text back into subtitles, restoring line breaks from the markers."""
    return [line.strip().replace(newline_marker, '\n') for line in translated_text.splitlines() if line.strip()]


def build_srt_content(subtitles, translated_texts):
    """Assemble SRT content from the subtitles and their translated texts"""
    result = []
    for i, sub in enumerate(subtitles):
        if i < len(translated_texts):
            result.extend([sub['number'], sub['timing'],
                          translated_texts[i], ''])
    return '\n'.join(result)


def translate_file(filepath):
    """
    Translate the single SRT file given as filepath.
    Splits it into blocks of block_size,
    passes each block to translate_block_with_validation,
    and assembles the results into the output SRT file.
    Global vars:
        key_index: index of the current key (for rotation)
        model_idx: index of the current model (for rotation)
    
    Args:
        filepath (str): path to the SRT file

    Returns:
        bool: True on success, False on error
    """
        
    if not os.path.isfile(filepath):
        if status_display:
            status_display.update(progress=f"⚠️ File not found: {filepath}")
        else:
            print(f"File not found: {filepath}")
        return False

    # Check the file extension
    if not filepath.lower().endswith('.srt'):
        status_display.update(progress="⚠️ Only .srt files are supported")
        return False

    # Read the file, detecting its encoding (UTF-8, falling back to cp1251)
    try:
        with open(filepath, 'r', encoding='utf-8') as f:
            content = f.read()
    except UnicodeDecodeError:
        with open(filepath, 'r', encoding='cp1251') as f:
            content = f.read()

    subtitles = parse_srt(content)
    total_subs = len(subtitles)

    if total_subs == 0:
        status_display.update(progress="⚠️ No subtitles found in the file")
        return False

    # Write the log header
    log_file_header(filepath, total_subs)

    # Process block by block
    all_translated_texts = []
    total_blocks = (total_subs + block_size - 1) // block_size

    global depth
    for i in range(0, total_subs, block_size):
        depth = 0
        block_end = min(i + block_size, total_subs)
        block_text = subtitles[i:block_end]
        block_num = i // block_size + 1

        # Update the progress
        progress_text = f"🧩 Block {block_num}/{total_blocks} (lines {i + 1}-{block_end} of {total_subs})"
        status_display.update(progress=progress_text)

        # Prepare the text to translate
        expected_lines = len(block_text)

        # Models are cycled per BLOCK:
        # if a block can't be translated with one model, the next one is tried
        # (see translate_block())
        block_success = False

        try:
            code, status, result = translate_block_with_validation(
                block_text, block_num)

            # Handle the result (retries/key rotation happen inside translate_block)
            if code == 200:
                log_translation(block_num, 'SUCCESS', expected_lines, len(
                    result.splitlines()))
                translated_texts = split_translated_block(result)
                all_translated_texts.extend(translated_texts)
                block_success = True
                # Consumed by the form's own progress bar for this file (see
                # ScriptProcess::DrainStream/TryParseProgressLine in SRTranslate.cpp) --
                # a plain line distinct from status_display's ANSI-redrawn screen above.
                print(f"PROGRESS: {block_num / total_blocks * 100:.1f}", flush=True)
            else:
                # translate_block failed after exhausting every model
                log_translation(block_num, 'ERROR', expected_lines, 0,
                                error_msg=f"[{code}] {status}", error_detail=result)

        except Exception as e:
            log_translation(block_num, 'EXCEPTION', expected_lines, 0,
                            error_msg=str(e), error_detail="Exception while calling translate_block_with_validation")

        if not block_success:
            status_display.update(
                progress=f"❌ Block {block_num} could not be translated by any model")
            # Log the fatal error for this file
            _log_write(f"✗ File translation failed\n")
            return False

    # Assemble the final SRT
    final_srt = build_srt_content(subtitles, all_translated_texts)

    # Build the output file name
    base_name = os.path.splitext(filepath)[0]
    if output_folder:
        # A relative output_folder is resolved against the translated file's own folder,
        # not cwd - files passed in one run may live in different folders.
        resolved_output_folder = output_folder
        if not os.path.isabs(resolved_output_folder):
            resolved_output_folder = os.path.join(
                os.path.dirname(os.path.abspath(filepath)), output_folder)
        if not os.path.exists(resolved_output_folder):
            os.makedirs(resolved_output_folder)
        base_name = os.path.join(resolved_output_folder, os.path.basename(base_name))
    output_filename = f"{base_name}.{target_lang.lower()}.{translator}.srt"

    # Save the file
    with open(output_filename, 'w', encoding='utf-8') as f:
        f.write(final_srt)

    return True


def translate_block_with_validation(subtitles, block_num):
    """
    Pass a block to translate_block,
    VALIDATE the result, and split the block on a mismatch.

    Returns:
        tuple: (code, status, result)

    Args:
        subtitles: list of subtitles to translate
        block_num: block number (for logging)
    """

    global depth
    if max_depth is not None and depth > max_depth:
        # Log that the depth limit was reached
        log_block_split(block_num, 'depth_limit', len(
            subtitles), 0, 0, depth)
        # Return an error - handled by translate_file
        return (400, 'RECURSION_DEPTH_EXCEEDED', f"Depth limit reached ({depth} > {max_depth})")

    # A single-subtitle block can't be split any further
    if len(subtitles) == 1:
        block_text = create_block_text(subtitles)
        code, status, result = translate_block(
            block_text, block_num)
        return (code, status, result)

    # Build the text from the subtitles
    block_text = create_block_text(subtitles)
    expected_count = len(subtitles)

    # Translate the block
    code, status, result = translate_block(block_text, block_num)

    # On a 200 response, check the line count
    if code == 200:

        # On a count mismatch - split the block
        if len(result.splitlines()) != expected_count or subtitles == result:
            if len(subtitles) == 1:
                # Nothing more to do - return as is
                return (code, status, result)

            mid = len(subtitles) // 2
            log_block_split(block_num, 'count_mismatch', len(
                subtitles), mid, len(subtitles) - mid, depth + 1)
            status_display.update(
                error_info=f"🔄 Block #{block_num} is being split due to a line count mismatch")

            # Recursively translate both halves

            depth += 1
            part1_code, part1_status, part1_result = translate_block_with_validation(
                subtitles[:mid], block_num)
            depth -= 1

            if part1_code != 200:
                return (part1_code, part1_status, part1_result)

            depth += 1
            part2_code, part2_status, part2_result = translate_block_with_validation(
                subtitles[mid:], block_num)
            depth -= 1
            if part2_code != 200:
                return (part2_code, part2_status, part2_result)

            return (200, 'OK', part1_result + '\n' + part2_result)

    # Not 200 - return the error (model switching happens inside translate_block)
    return (code, status, result)


def translate_block(block_text, block_num=0):
    """Translate a block with built-in error handling, key rotation and model switching.
    Used by translate_block_with_validation.
    Uniform across all translators (deepl, gemini, gpt, claude, google, custom).

    Once the retries for one model are exhausted, it automatically moves on to the next.

    Uses the module-level configuration (source_lang, models, max_retries, retry_delay).

    Args:
        block_text: text to translate
        translator (global): translator name ('deepl', 'gemini', 'gpt', ...) - the current model
        target_lang (global): target language
        block_num: block number (for logging)
        key_index (global): index of the current key of the current translator,
                  tracked across calls for key rotation.
        translators_list (global): translators to fall back through, in order

    Returns:
        tuple: (code, status, result) where code=200 on success, or an error code when everything failed
    """

    # Rotation state lives in module-level globals
    global translator, key_index, model_idx
    indent = "  " * (depth + 1)
    last_key_index = key_index
    
    # OUTER LOOP: iterate over models
    while model_idx < len(translators_list):
        # Current model (starting from model_idx)
        server_error_retries = 0
        translator = translators_list[model_idx]
        cfg = translators[translator]
        cfg['extra_params']['debug_suffix'] = f"_block{block_num}"
        api_keys = cfg['keys']
        if not api_keys:
            _log_write(
                f"{indent}⚠️ No keys for {translator.upper()} - moving on to the next model\n")
            model_idx += 1
            continue

        # Log the model switch (unless it's the first model)
        if model_idx > 0:
            _log_write(
                f"{indent}✨ Switching model to {translator.upper()}\n")
            status_display.update(
                error_info=f"✨ Switching model to {translator.upper()}")

        # Try every key, plus max_retries attempts for server errors
        while key_index < len(api_keys):
            api_key = api_keys[key_index]
            model = cfg['model']
            status_display.update(key_display=api_key,
                                  translator=translator)
            if key_index != last_key_index:
                last_key_index = key_index
                _log_write(f"{indent}🔑 Switching key to {api_key[:4]}***{api_key[-4:]}\n")
                status_display.update(error_info=f"🔑 Switching key ({key_index+1}/{len(api_keys)})")

            try:
                result_tuple = cfg['func'](
                    text=block_text,
                    target_language=target_lang,
                    api_key=api_key,
                    model=model,
                    source_language=source_lang,
                    promt=(user_prompt or None) if translator in PROMPT_TRANSLATORS else None,
                    **cfg['extra_params']
                )
                code, status, result = result_tuple if isinstance(result_tuple, tuple) and len(
                    result_tuple) == 3 else (500, 'EXCEPTION', str(result_tuple))

                # Handle the result
                if code == 200:
                    return code, status, result

                elif 400 <= code < 500:
                    # Auth/key error - try the next key (does NOT count as a retry!)
                    _log_write(f"{indent}⚠️ [{code}] {status}\n")
                    key_index += 1
                    server_error_retries = 0
                    continue

                elif code >= 500:
                    # Server error - counts as a retry
                    server_error_retries += 1
                    _log_write(
                        f"{indent}⚠️ [{code}] {status} - attempt {server_error_retries}/{max_retries}\n")
                    status_display.update(
                        error_info=f"⚠️ [{code}] {status} - attempt {server_error_retries}/{max_retries}")
                    if server_error_retries < max_retries:
                        time.sleep(retry_delay)
                        continue
                    else:
                        # Retries exhausted for THIS model - move on to the next one
                        _log_write(
                            f"{indent}⚠️ All {max_retries} attempts exhausted for {translator.upper()}\n")
                        break  # Leave the inner retry loop for the next model

                else:
                    # Unknown code
                    return code, status, result

            except Exception as e:
                server_error_retries += 1
                _log_write(
                    f"{indent}⚠️ [{code}] {status} - attempt {server_error_retries}/{max_retries}\n")
                status_display.update(
                    error_info=f"⚠️ [{code}] {status} - attempt {server_error_retries}/{max_retries}")
                if server_error_retries < max_retries:
                    time.sleep(retry_delay)
                    continue
                else:
                    # Retries exhausted for THIS model - move on to the next one
                    _log_write(
                        f"{indent}⚠️ All {max_retries} attempts exhausted for {translator.upper()}\n")
                    key_index = 0  # Reset the key index for the next model
                    break  # Leave the inner retry loop for the next model
        
        # After the inner loop - move on to the next model
        model_idx += 1
        key_index, last_key_index = 0, 0  # Reset the key index for the next model

    # Leaving the OUTER model loop without success means every model is exhausted
    return 500, 'FAILED', f'Failed to translate the block after trying all {len(translators_list)} models'


def enter_app_root():
    """Switch the cwd to the portable app's root folder when running packaged.

    settings.ini, the key files and logs/ are all resolved relative to the cwd.
    The GUI launches the packaged script with its own folder (the app root) as
    the cwd, but a direct call from a terminal starts it in an arbitrary folder.
    The packaged exe lives in <root>/resources/py_scripts/, so when that layout
    is detected the cwd moves to <root> and the GUI's settings.ini is used.
    Running from source (python SRTranslate.py) keeps the current folder.
    """
    if not getattr(sys, 'frozen', False):
        return
    exe_dir = os.path.dirname(os.path.abspath(sys.executable))
    resources_dir = os.path.dirname(exe_dir)
    if (os.path.basename(exe_dir).lower() == 'py_scripts'
            and os.path.basename(resources_dir).lower() == 'resources'):
        os.chdir(os.path.dirname(resources_dir))


def main():
    """Entry point - processes one or more files.

    Returns True if every given file was translated successfully, otherwise False --
    see if __name__ == "__main__" below, which turns this into the process exit code
    (0/1) the form (SRTranslate.cpp) uses to tell Complete from Failure.
    """

    if len(sys.argv) < 2:
        print(
            "Usage: python SRTranslate.py <file1.srt> [file2.srt] ...")
        print("Drag one or more .srt files onto this script")
        return True

    # Files to process, from the command line. Made absolute before
    # enter_app_root() may change the cwd, so relative paths keep pointing
    # at the files the caller meant.
    files = [os.path.abspath(f) for f in sys.argv[1:]]
    enter_app_root()

    # Load the configuration into globals
    load_config()

    global key_index, model_idx
    total_files = len(files)
    success_count = 0
    error_count = 0
    batch_info = []
    for idx, filepath in enumerate(files, 1):
        batch_count = f"{idx}/{total_files}"
        batch_info.append(f"📄 {os.path.basename(filepath)} ⏳")
        # Refresh the status display for the new file
        status_display.update(batch_count=batch_count,
                              batch_info=batch_info)

        key_index = 0  # Index of the current key, for rotation
        model_idx = 0  # Index of the current model, for rotation
        # Translate the file, switching models per block as needed
        if translate_file(filepath):
            success_count += 1
            batch_info[-1] = batch_info[-1].rstrip('⏳') + "✓"
        else:
            error_count += 1
            batch_info[-1] = batch_info[-1].rstrip('⏳') + "✗"

    # Print the summary
    status_display.update(batch_info=batch_info)
    print()
    if error_count == 0:
        print(
            f"✓ All files translated successfully ({success_count}/{total_files})\n")
    else:
        print(
            f"⚠ Processed: {total_files}, Succeeded: {success_count}, Failed: {error_count}\n")

    return error_count == 0


if __name__ == "__main__":
    # The form launches this script once per file and tells Complete from Failure
    # purely by this process's exit code (see OnScriptProcessFinished in
    # SRTranslate.cpp) -- so success has to survive as a real exit code, not just
    # get swallowed by one of the except branches below like it used to.
    success = True
    try:
        success = main()
    except SystemExit as e:
        # SystemExit is used to stop once all keys are used up
        print(f"\n{e}")
        success = False
    except Exception as e:
        print(f"\n[ERROR]: {e}")
        import traceback
        traceback.print_exc()
        success = False
    finally:
        # Wait for a key press when run interactively (e.g. launched from Explorer)
        if sys.stdin and sys.stdin.isatty():
            print("\nPress any key to exit...")
            try:
                import msvcrt
                msvcrt.getch()
            except Exception:
                input("\nPress Enter to exit...")

    sys.exit(0 if success else 1)
