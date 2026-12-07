import requests


def _normalize_base_url(base_url):
    """Strip a trailing /chat/completions from base_url. Some aggregators (e.g. OpenRouter)
    document the full endpoint URL (https://openrouter.ai/api/v1/chat/completions) rather
    than the bare base URL (https://api.aitunnel.ru/v1), and users may paste it as is.
    Without this normalization the path would end up doubled
    (.../chat/completions/chat/completions) and return 404 even with a perfectly valid key.
    """
    base = base_url.rstrip('/')
    if base.endswith('/chat/completions'):
        base = base[:-len('/chat/completions')]
    return base


def Translate(text, target_language, api_key, model, source_language=None, promt=None, debug_suffix="",
               base_url="https://api.aitunnel.ru/v1", **extra_params):
    """
    Translate text through any OpenAI-compatible AI aggregator
    (aitunnel.ru by default, or any other -- e.g. airouter.io --
    set via base_url). Uses the standard /chat/completions endpoint,
    like GPTTranslate, but with a configurable base_url and an arbitrary model name.

    Args:
        text (str): source text
        target_language (str): target language (e.g. 'RU', 'EN')
        api_key (str): aggregator API key
        model (str): model name at the aggregator (e.g. 'deepseek-v4-pro', 'gpt-4o-mini', 'auto')
        source_language (str|None): source language, or None to auto-detect
        promt (str|None): user-editable role part of the prompt ([PROMPT]/prompt in settings.ini), prepended
        debug_suffix (str): suffix that tags log entries for debugging
        base_url (str): aggregator base URL, without a trailing /chat/completions
        **extra_params: additional parameters (ignored)

    Returns:
        tuple: (code, status, result)
    """
    # Language mapping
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

    # System prompt aware of the ␤ dialogue line-break markers -- identical to GPTTranslate,
    # since most aggregators route to models of the same (OpenAI-compatible) family.
    system_prompt = (
        "STRICT RULES:\n"
        "1. Return EXACTLY the same number of lines as input\n"
        "2. Each input line = one output line\n"
        "3. If you see ␤ in a line, keep it in EXACT same position - it marks dialogue line breaks\n"
        "4. NEVER add ␤ where there wasn't one\n"
        "5. NEVER remove ␤ that exists\n"
        "6. NEVER split one line into multiple lines\n"
        "7. Translate naturally and faithfully for subtitles"
    )

    # Build the user prompt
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

    url = _normalize_base_url(base_url) + '/chat/completions'

    headers = {
        'Content-Type': 'application/json',
        'Authorization': f'Bearer {api_key}'
    }

    data = {
        'model': model,
        'messages': [
            {'role': 'system', 'content': system_prompt},
            {'role': 'user', 'content': user_prompt}
        ],
        'temperature': 0.25,  # Low temperature for accuracy and determinism
        'top_p': 1,  # Full probability range
        'frequency_penalty': 0,  # Don't penalize repetition (matters for subtitles)
        'presence_penalty': 0,  # Don't push toward new topics
        'max_tokens': 4096  # Enough for most subtitle blocks
    }

    try:
        response = requests.post(url, headers=headers, json=data, timeout=60)
        code = response.status_code
        try:
            result = response.json()
        except Exception:
            result = None

        # Log the raw response for debugging
        import json
        import datetime

        logfile = "./logs/custom_responce_log.jsonl"
        entry = {
            'timestamp': datetime.datetime.now().isoformat(),
            'debug_suffix': debug_suffix,
            'base_url': base_url,
            'response': result
        }
        # Append the entry as a single JSON line
        try:
            with open(logfile, 'a', encoding='utf-8') as f:
                json.dump(entry, f, ensure_ascii=False)
                f.write("\n")
        except Exception:
            # Not critical -- if logging fails, just carry on
            pass

        if code == 200:
            if result and 'choices' in result and len(result['choices']) > 0:
                translated_text = result['choices'][0]['message']['content'].strip(
                )
                return 200, 'OK', translated_text
            else:
                return 200, 'NO_RESULT', 'No result in the response'
        elif code == 401:
            return 401, 'AUTH_FAILED', response.text
        elif code == 429:
            error_text = response.text
            if 'quota' in error_text.lower():
                return 429, 'QUOTA_EXCEEDED', error_text
            else:
                return 429, 'RATE_LIMIT', error_text
        elif code == 400:
            return 400, 'BAD_REQUEST', response.text
        elif code == 403:
            return 403, 'FORBIDDEN', response.text
        elif 400 <= code < 500:
            return code, 'CLIENT_ERROR', response.text
        elif 500 <= code < 600:
            return code, 'SERVER_ERROR', response.text
        else:
            return code, 'UNKNOWN', response.text
    except requests.exceptions.Timeout:
        return 500, 'TIMEOUT', 'Response timed out.'
    except requests.exceptions.ConnectionError as e:
        return 500, 'CONNECTION_ERROR', str(e)
    except KeyError as e:
        return 500, 'PARSE_ERROR', f'Invalid response format: {str(e)}'
    except Exception as e:
        return 500, 'EXCEPTION', str(e)


# Usage example
if __name__ == "__main__":
    sample_text = "Hello, how are you?\nI'm fine, thanks!"
    api_key = "your-api-key-here"
    translated = Translate(sample_text, "RU", api_key, model="deepseek-v4-pro")
    print("Translation:", translated)
