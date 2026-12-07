import requests

# ver. 26.11.24 -- CLAUDE translator (Anthropic Messages API), modeled on GPTTranslate.py.
# Built on plain requests rather than the anthropic SDK -- like the other *Translate.py modules --
# to avoid pulling a new dependency into the portable build.

API_URL = 'https://api.anthropic.com/v1/messages'
API_VERSION = '2026-10-21'
# Model reasoning effort. Subtitle translation is a simple task, so 'low' is faster and cheaper.
# temperature/top_p are deliberately not sent: current Claude models (and API 2026-10-21)
# removed the sampling parameters -- sending them returns 400.
EFFORT = 'low'


def Translate(text, target_language, api_key, model="claude-opus-5-5", source_language=None, promt=None, debug_suffix=""):
    """
    Translate text with the Anthropic Claude API.
    Tuned for context-aware subtitle translation that preserves the line structure.

    Args:
        text (str): source text
        target_language (str): target language (e.g. 'RU', 'EN')
        api_key (str): Anthropic API key
        model (str): model name (claude-opus-5-5, claude-sonnet-5-5, claude-haiku-5-5, ...)
        source_language (str|None): source language, or None to auto-detect
        promt (str|None): user-editable role part of the prompt ([PROMPT]/prompt in settings.ini), prepended
        debug_suffix (str): suffix that tags log entries for debugging

    Returns:
        tuple: (code, status, text)
    """
    language_map = {
        'RU': 'Russian',
        'EN': 'English',
        'DE': 'German',
        'FR': 'French',
        'ES': 'Spanish',
        'IT': 'Italian',
        'PT': 'Portuguese',
        'PL': 'Polish',
        'UK': 'Ukrainian',
        'JA': 'Japanese',
        'ZH': 'Chinese',
        'KO': 'Korean',
        'AR': 'Arabic',
        'TR': 'Turkish',
        'NL': 'Dutch',
        'SV': 'Swedish',
        'DA': 'Danish',
        'NO': 'Norwegian',
        'FI': 'Finnish'
    }

    target_lang = language_map.get(target_language.upper(), target_language)

    # System prompt aware of the ␤ dialogue line-break markers (the same marker
    # SRTranslate.py inserts -- see newline_marker in load_config()).
    system_prompt = (
        "STRICT RULES:\n"
        "1. Return EXACTLY the same number of lines as input\n"
        "2. Each input line = one output line\n"
        "3. If you see ␤ in a line, keep it in EXACT same position - it marks dialogue line breaks\n"
        "4. NEVER add ␤ where there wasn't one\n"
        "5. NEVER remove ␤ that exists\n"
        "6. NEVER split one line into multiple lines\n"
        "7. Output only the translated lines - no comments, no numbering, no explanations\n"
        "8. Translate naturally and faithfully for subtitles"
    )

    source_lang_text = ""
    if source_language:
        source_lang = language_map.get(
            source_language.upper(), source_language)
        source_lang_text = f" from {source_lang}"

    line_count = len(text.splitlines())
    user_prompt = f"Translate{source_lang_text} to {target_lang}.\n\nInput: {line_count} lines\n\n{text}\n\nOutput: {line_count} lines, same ␤ positions."

    # The role (user-editable) part of the prompt -- from settings.ini ([PROMPT]/prompt, edited in
    # the form) -- is prepended to the system prompt, ahead of the fixed STRICT RULES.
    if promt:
        system_prompt = f"{promt.strip()}\n\n{system_prompt}"

    headers = {
        'Content-Type': 'application/json',
        'x-api-key': api_key,
        'anthropic-version': API_VERSION
    }

    data = {
        'model': model,
        'max_tokens': 16000,
        'system': system_prompt,
        'messages': [
            {'role': 'user', 'content': user_prompt}
        ],
        'output_config': {'effort': EFFORT}
    }

    try:
        response = requests.post(API_URL, headers=headers, json=data, timeout=180)
        # Older models (e.g. claude-haiku-4-5) don't know the effort parameter -- retry without it.
        if response.status_code == 400 and 'effort' in response.text.lower():
            data.pop('output_config', None)
            response = requests.post(API_URL, headers=headers, json=data, timeout=180)

        code = response.status_code
        try:
            result = response.json()
        except Exception:
            result = None

        # Log the raw response for debugging
        import json
        import datetime

        logfile = "./logs/claude_responce_log.jsonl"
        entry = {
            'timestamp': datetime.datetime.now().isoformat(),
            'debug_suffix': debug_suffix,
            'response': result
        }
        try:
            with open(logfile, 'a', encoding='utf-8') as f:
                json.dump(entry, f, ensure_ascii=False)
                f.write("\n")
        except Exception:
            pass

        if code == 200:
            if not result:
                return 200, 'NO_RESULT', 'No result in the response'
            if result.get('stop_reason') == 'refusal':
                # Same as Gemini's SAFETY: code 200, so SRTranslate splits the block and retries the halves.
                details = result.get('stop_details') or {}
                return 200, 'REFUSAL', f"Claude refused to translate ({details.get('category')})"
            # content may contain thinking blocks -- keep only the text ones.
            texts = [b.get('text', '') for b in result.get('content', []) if b.get('type') == 'text']
            translated_text = ''.join(texts).strip()
            if not translated_text:
                return 200, 'NO_RESULT', 'No result in the response'
            if result.get('stop_reason') == 'max_tokens':
                return 200, 'MAX_TOKENS', translated_text
            return 200, 'OK', translated_text
        elif code == 401:
            return 401, 'AUTH_FAILED', response.text
        elif code == 429:
            return 429, 'RATE_LIMIT', response.text
        elif code == 400:
            return 400, 'BAD_REQUEST', response.text
        elif code == 403:
            return 403, 'FORBIDDEN', response.text
        elif 400 <= code < 500:
            return code, 'CLIENT_ERROR', response.text
        elif 500 <= code < 600:
            # 529 = overloaded -- a server error, retried by SRTranslate.translate_block()
            return code, 'SERVER_ERROR', response.text
        else:
            return code, 'UNKNOWN', response.text
    except requests.exceptions.Timeout:
        return 500, 'TIMEOUT', 'Response timed out.'
    except requests.exceptions.ConnectionError as e:
        return 500, 'CONNECTION_ERROR', str(e)
    except Exception as e:
        return 500, 'EXCEPTION', str(e)


# Usage example
if __name__ == "__main__":
    sample_text = "Hello, how are you?\nI'm fine, thanks!"
    api_key = "your-api-key-here"
    translated = Translate(sample_text, "RU", api_key)
    print("Translation:", translated)
