import requests


def Translate(text, target_language, api_key, model="gemini-2.0-flash-exp", source_language=None, promt=None, debug_suffix=""):
    """
    Translate text with the Google Gemini API.
    Tuned for context-aware subtitle translation that preserves the line structure.

    Args:
        text (str): source text
        target_language (str): target language (e.g. 'RU', 'EN')
        api_key (str): Google Gemini API key
        model (str): model to use (gemini-2.0-flash-exp, gemini-1.5-flash, gemini-1.5-pro)
        source_language (str|None): source language, or None to auto-detect
        promt (str|None): user-editable role part of the prompt ([PROMPT]/prompt in settings.ini), prepended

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

    # Build the source-language part of the prompt
    source_lang_text = ""
    if source_language:
        source_lang = language_map.get(
            source_language.upper(), source_language)
        source_lang_text = f" from {source_lang}"

    # Technical (non-editable) prompt, aware of the ␤ dialogue line-break markers.
    # The role part ("You are a professional subtitle translator...") is no longer hardcoded:
    # it arrives in promt from settings.ini ([PROMPT]/prompt, edited in the form) and is
    # prepended to the prompt -- see SRTranslate.py.
    prompt = f"""Task: Translate{source_lang_text} to {target_lang}.

        STRICT RULES:
        1. Input has {len(text.splitlines())} lines → output MUST have {len(text.splitlines())} lines
        2. One input line = one output line
        3. If you see ␤ in a line, keep it in EXACT same position
        4. NEVER add ␤ where there wasn't one
        5. NEVER remove ␤ that exists
        6. NEVER split one line into multiple lines

        Text to translate:

        {text}

        Output: {len(text.splitlines())} lines, same ␤ positions."""

    if promt:
        prompt = f"{promt.strip()}\n\n{prompt}"

    # Gemini model endpoint
    url = f'https://generativelanguage.googleapis.com/v1beta/models/{model}:generateContent?key={api_key}'

    headers = {
        'Content-Type': 'application/json'
    }

    data = {
        'contents': [{
            'parts': [{
                'text': prompt
            }]
        }],
        'generationConfig': {
            'temperature': 0.2,  # low temperature for maximum accuracy
            'topP': 0.9,  # Focus on the most likely tokens
            'topK': 20,  # Fewer options = more determinism
            'maxOutputTokens': 8192,  # Upper bound for long subtitle blocks
            'candidateCount': 1,  # A single candidate for determinism
            'stopSequences': [],  # Don't stop on any special sequences
            'presencePenalty': 0.0,  # Don't push toward new topics
            'frequencyPenalty': 0.0  # Don't penalize repetition
        },
        'safetySettings': [
            {'category': 'HARM_CATEGORY_HARASSMENT', 'threshold': 'BLOCK_NONE'},
            {'category': 'HARM_CATEGORY_HATE_SPEECH', 'threshold': 'BLOCK_NONE'},
            {'category': 'HARM_CATEGORY_SEXUALLY_EXPLICIT', 'threshold': 'BLOCK_NONE'},
            {'category': 'HARM_CATEGORY_DANGEROUS_CONTENT', 'threshold': 'BLOCK_NONE'}
            # Disable the 4 main safety filters
        ]
    }

    try:
        response = requests.post(url, headers=headers, json=data, timeout=60)
        code = response.status_code
        try:
            result = response.json()
        except Exception:
            result = None

        # Log the raw response for debugging (appended to one shared file)
        import json
        import datetime

        logfile = "./logs/gemini_responce_log.jsonl"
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
            if 'candidates' in result and len(result['candidates']) > 0:
                candidate = result['candidates'][0]
                if 'finishReason' in candidate:
                    finish_reason = candidate['finishReason']
                    if finish_reason == 'SAFETY':
                        return 200, 'SAFETY', 'Content blocked by Gemini safety filters'
                    elif finish_reason == 'RECITATION':
                        return 200, 'RECITATION', 'Content blocked (recitation of training data)'
                if 'content' in candidate and 'parts' in candidate['content']:
                    translated_text = candidate['content']['parts'][0]['text'].strip(
                    )
                    return 200, 'OK', translated_text
                else:
                    return 200, 'NO_RESULT', 'Unexpected response structure. Check gemini_responce_log.jsonl'
            else:
                error_detail = 'No candidates in the response.'
                if 'promptFeedback' in result:
                    error_detail += f" Reason: {result['promptFeedback']}"
                return 200, 'NO_CANDIDATES', error_detail
        else:
            # Error: keep only error['message'] and error['status']
            error_message = None
            error_status = 'UNKNOWN'
            if result and isinstance(result, dict) and 'error' in result:
                error_message = result['error'].get('message', None)
                error_status = result['error'].get('status', 'UNKNOWN')
            if error_message:
                return code, error_status, error_message
            else:
                return code, error_status, 'Unknown Gemini API error'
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
    sample_text = "Hello, how are you?"
    api_key = "your-api-key-here"
    translated = Translate(sample_text, "RU", api_key)
    print("Translation:", translated)
