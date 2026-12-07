import requests


def Translate(text, target_language, api_key, model="deepl", source_language=None, promt=None, debug_suffix="", **extra_params):
    """
    Translate text with the DeepL API (via requests).
    Shares the same interface as the GPT and Gemini translators.

    Args:
        text (str): source text
        target_language (str): target language (e.g. 'RU')
        api_key (str): DeepL API key
        model (str): model parameter (ignored, kept for interface compatibility)
        source_language (str|None): source language, or None to auto-detect
        promt (str|None): 'more', 'less' or None -- passed to DeepL as formality
        debug_suffix (str): suffix that tags log entries for debugging
        **extra_params: additional parameters (ignored)

    Returns:
        tuple: (code, status, result)
    """
    # Language mapping
    language_map = {
        'RU': 'RU',
        'EN': 'EN-US',
        'DE': 'DE',
        'FR': 'FR',
        'ES': 'ES',
        'IT': 'IT',
        'PT': 'PT-BR',
        'PL': 'PL',
        'UK': 'UK',
        'JA': 'JA',
        'ZH': 'ZH',
        'KO': 'KO',
        'AR': 'AR',
        'TR': 'TR',
        'NL': 'NL',
        'SV': 'SV',
        'DA': 'DA',
        'NO': 'NO',
        'FI': 'FI'
    }

    target_lang = language_map.get(
        target_language.upper(), target_language.upper())
    source_lang = language_map.get(source_language.upper(
    ), source_language.upper()) if source_language else None

    url = 'https://api-free.deepl.com/v2/translate'
    headers = {
        'Authorization': f'DeepL-Auth-Key {api_key}'
    }
    data = {
        'text': text,
        'target_lang': target_lang
    }

    if source_lang:
        data['source_lang'] = source_lang
    if promt and promt.lower() in ('more', 'less'):
        data['formality'] = promt.lower()

    try:
        response = requests.post(url, headers=headers, data=data, timeout=60)
        code = response.status_code
        try:
            result = response.json()
        except Exception:
            result = None

        # Log the raw response for debugging
        import json
        import datetime

        logfile = "./logs/deepl_responce_log.jsonl"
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
            if result:
                translated_text = result['translations'][0]['text']
                return 200, 'OK', translated_text
            else:
                return 200, 'NO_RESULT', 'No result in the response'
        elif code == 400:
            error_text = response.text
            if 'AUTH_FAILED' in error_text or 'Invalid auth_key' in error_text:
                return 400, 'AUTH_FAILED', error_text
            else:
                return 400, 'BAD_REQUEST', error_text
        elif code == 403:
            return 403, 'FORBIDDEN', response.text
        elif code == 429:
            return 429, 'RATE_LIMIT', response.text
        elif code == 456:
            return 456, 'QUOTA_EXCEEDED', response.text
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
    except KeyError as e:
        return 500, 'PARSE_ERROR', f'Invalid response format: {str(e)}'
    except Exception as e:
        return 500, 'EXCEPTION', str(e)


# Usage example
if __name__ == "__main__":
    sample_text = "Hallo, wie geht es dir?"
    api_key = "your-api-key-here"
    translated = Translate(sample_text, "RU", api_key)
    print("Translation:", translated)
