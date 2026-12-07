import requests


def Translate(text, target_language, api_key=None, model="google", source_language=None, promt=None, debug_suffix="", **extra_params):
    """
    Translate text with the free (unofficial) Google Translate API --
    the same endpoint browser translation extensions use.
    Shares the DeepL/GPT/Gemini interface expected by translate_block().

    Unlike the other translators it needs NO API key and has no model choice:
    api_key and model are accepted only to keep the interface uniform and are
    ignored entirely. See SRTranslate.py, which puts a single placeholder key into
    the key list for 'google' so the key/model rotation logic keeps working.

    Args:
        text (str): source text
        target_language (str): target language (e.g. 'RU')
        api_key: ignored (interface compatibility)
        model: ignored (interface compatibility)
        source_language (str|None): source language, or None to auto-detect
        promt: ignored -- the free Google Translate endpoint has no prompts
        debug_suffix (str): suffix that tags log entries for debugging
        **extra_params: additional parameters (ignored)

    Returns:
        tuple: (code, status, result)
    """
    language_map = {
        'RU': 'ru', 'EN': 'en', 'DE': 'de', 'FR': 'fr', 'ES': 'es', 'IT': 'it',
        'PT': 'pt', 'PL': 'pl', 'UK': 'uk', 'JA': 'ja', 'ZH': 'zh-CN', 'KO': 'ko',
        'AR': 'ar', 'TR': 'tr', 'NL': 'nl', 'SV': 'sv', 'DA': 'da', 'NO': 'no', 'FI': 'fi'
    }

    target_lang = language_map.get(target_language.upper(), target_language.lower())
    source_lang = language_map.get(source_language.upper(
    ), source_language.lower()) if source_language else 'auto'

    url = 'https://translate.googleapis.com/translate_a/single'
    headers = {
        # Without a plausible User-Agent the unofficial endpoint is quicker to block
        # requests as automated.
        'User-Agent': 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 '
                      '(KHTML, like Gecko) Chrome/124.0 Safari/537.36'
    }
    data = {
        'client': 'gtx',
        'sl': source_lang,
        'tl': target_lang,
        'dt': 't',
        'q': text
    }

    try:
        # POST (not GET) keeps a long subtitle block in the request body rather than
        # in the URL query string, which has a practical length limit.
        response = requests.post(url, headers=headers, data=data, timeout=60)
        code = response.status_code
        try:
            result = response.json()
        except Exception:
            result = None

        # Log the raw response for debugging
        import json
        import datetime

        logfile = "./logs/google_responce_log.jsonl"
        entry = {
            'timestamp': datetime.datetime.now().isoformat(),
            'debug_suffix': debug_suffix,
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
            # Successful response: a nested array like [[[translated, original, ...], ...], ...]
            if result and isinstance(result, list) and result[0]:
                translated_text = ''.join(
                    segment[0] for segment in result[0] if segment and segment[0])
                if translated_text:
                    return 200, 'OK', translated_text
            return 200, 'NO_RESULT', 'No result in the response'
        elif code == 429:
            return 429, 'RATE_LIMIT', response.text
        elif code == 403:
            return 403, 'FORBIDDEN', response.text
        elif 400 <= code < 500:
            return code, 'CLIENT_ERROR', response.text
        elif 500 <= code < 600:
            return code, 'SERVER_ERROR', response.text
        else:
            return code, 'UNKNOWN', response.text
    except requests.exceptions.Timeout:
        return 500, 'TIMEOUT', 'Response timed out'
    except requests.exceptions.ConnectionError as e:
        return 500, 'CONNECTION_ERROR', str(e)
    except (KeyError, IndexError, TypeError) as e:
        return 500, 'PARSE_ERROR', f'Invalid response format: {str(e)}'
    except Exception as e:
        return 500, 'EXCEPTION', str(e)


# Usage example
if __name__ == "__main__":
    sample_text = "Hello, how are you?\nI'm fine, thanks!"
    translated = Translate(sample_text, "RU", api_key="not-needed")
    print("Translation:", translated)
