import random
import time

""" AI RESPONSES REFERENCE
    GEMINI RESPONSE
    400	INVALID_ARGUMENT	The request body is malformed.	There is a typo, or a missing required field in your request.	Check the API reference for request format, examples, and supported versions. Using features from a newer API version with an older endpoint can cause errors.
    400	FAILED_PRECONDITION	Gemini API free tier is not available in your country. Please enable billing on your project in Google AI Studio.	You are making a request in a region where the free tier is not supported, and you have not enabled billing on your project in Google AI Studio.	To use the Gemini API, you will need to setup a paid plan using Google AI Studio.
    403	PERMISSION_DENIED	Your API key doesn't have the required permissions.	You are using the wrong API key; you are trying to use a tuned model without going through proper authentication.	Check that your API key is set and has the right access. And make sure to go through proper authentication to use tuned models.
    404	NOT_FOUND	The requested resource wasn't found.	An image, audio, or video file referenced in your request was not found.	Check if all parameters in your request are valid for your API version.
    429	RESOURCE_EXHAUSTED	You've exceeded the rate limit.	You are sending too many requests per minute with the free tier Gemini API.	Verify that you're within the model's rate limit. Request a quota increase if needed.
    500	INTERNAL	An unexpected error occurred on Google's side.	Your input context is too long.	Reduce your input context or temporarily switch to another model (e.g. from Gemini 2.5 Pro to Gemini 2.5 Flash) and see if it works. Or wait a bit and retry your request. If the issue persists after retrying, please report it using the Send feedback button in Google AI Studio.
    503	UNAVAILABLE	The service may be temporarily overloaded or down.	The service is temporarily running out of capacity.	Temporarily switch to another model (e.g. from Gemini 2.5 Pro to Gemini 2.5 Flash) and see if it works. Or wait a bit and retry your request. If the issue persists after retrying, please report it using the Send feedback button in Google AI Studio.
    504	DEADLINE_EXCEEDED	The service is unable to finish processing within the deadline.	Your prompt (or context) is too large to be processed in time.	Set a larger 'timeout' in your client request to avoid this error.

    GPT RESPONSE
    401    Invalid Authentication
    401    Incorrect API key provided
    401    You must be a member of an organization to use the API
    401    IP not authorized
    403    Country, region, or territory not supported
    429    Rate limit reached for requests
    429    You exceeded your current quota, please check your plan and billing details
    500    The server had an error while processing your request
    503    The engine is currently overloaded, please try again later
    503    Slow Down

    DEEPL RESPONSE
    400    Bad request. Please check error message and your parameters
    403    Authorization failed. Please supply a valid auth_key parameter
    404    The requested resource could not be found
    413    The request size exceeds the limit
    414    Request-URI Too Long
    429    Too many requests. Please wait and resend your request
    456    Quota exceeded. The character limit has been reached
    5**    Internal error

    CLAUDE RESPONSE
    400    invalid_request_error
    401    authentication_error
    403    permission_error
    404    not_found_error
    413    request_too_large
    429    rate_limit_error
    500    api_error
    529    overloaded_error

    DeepSeek RESPONSE
    400    Invalid Format
    401    Authentication Fails
    402    Insufficient Balance
    422    Invalid Parameters
    429    Rate Limit Reached
    500    Server Error
    503    Server Overloaded
"""

""" Response pool: code -> list of statuses
    RESPONSE_POOL = {
        200: ['OK', 'PROHIBITED_CONTENT', 'NO_RESULT'],
        400: ['INVALID_REQUEST', 'BAD_REQUEST', 'INVALID_ARGUMENT'],
        401: ['AUTH_FAILED'],
        403: ['FORBIDDEN', 'ACCESS_DENIED', 'PERMISSION_DENIED'],
        429: ['RESOURCE_EXHAUSTED', 'QUOTA_EXCEEDED', 'RATE_LIMIT'],
        500: ['TIMEOUT', 'CONNECTION_ERROR'],
        503: ['SERVICE_UNAVAILABLE']
    }
"""

def Translate(text, target_language, api_key, model="gemini-2.0-flash-exp", source_language=None, promt=None, debug_suffix=""):
    """ DESCRIPTION
        FAKE translator for testing the error-handling logic.
        Returns a random code and status from the pool below.

        Args:
            text (str): source text
            target_language (str): target language (unused)
            api_key (str): API key (unused)
            model (str): model (unused)
            source_language (str|None): source language (unused)
            promt (str|None): extra instructions (unused)

        Returns:
            tuple: (code, status, result)
    """


    RESPONSE_POOL = {
        200: ['OK', 'PROHIBITED_CONTENT', 'NO_RESULT'],
        400: ['INVALID_REQUEST', 'BAD_REQUEST', 'INVALID_ARGUMENT'],
        401: ['AUTH_FAILED'],
        403: ['FORBIDDEN', 'ACCESS_DENIED', 'PERMISSION_DENIED'],
        429: ['RESOURCE_EXHAUSTED', 'QUOTA_EXCEEDED', 'RATE_LIMIT'],
        500: ['TIMEOUT', 'CONNECTION_ERROR'],
        503: ['SERVICE_UNAVAILABLE']
    }

    # Split the input into lines (keeping the original separator)
    lines = text.splitlines()
    line_count = len(lines)

    ok = [35, 35, 35]  # weights for the returned line count: exact, +1, -1
    # Generate fake text -- "FAKE TEXT" repeated the chosen number of times
    fake_result = '\n'.join(['FAKE TEXT'] * max(random.choices([line_count, line_count+1, line_count-1], weights=ok, k=1)[0], 0))

    # Pick a random response code
    # Weighted pick of the response code (see the weights below)
    codes = list(RESPONSE_POOL.keys())
    weights = []
    for c in codes:
        if c == 200:
            weights.append(30)
        elif c >= 500:
            weights.append(30)
        elif c >= 400:
            weights.append(30)
        else:
            # spread the remainder evenly
            weights.append(10 / (len(codes) - 1))

    code = random.choices(codes, weights=weights, k=1)[0]

    # Pick a status for the chosen code
    status = random.choice(RESPONSE_POOL[code])

    # For a successful (200 OK) response return the fake text
    if code == 200:
        result = fake_result
        status = random.choices(RESPONSE_POOL[code], ok, k=1)[0]  # sometimes return other statuses
        time.sleep(1)  # simulate translation latency
    else:
        # For errors return an error description
        result = f"Fake error: {status}"
        time.sleep(1)

    return code, status, result


# Usage example
if __name__ == "__main__":
    sample_text = "Hello, how are you?\nI'm fine, thanks!"
    api_key = "fake-key"

    print("Testing FakeTranslate:\n")
    for i in range(5):
        code, status, result = Translate(sample_text, "RU", api_key)
        print(f"Attempt {i+1}: [{code}] [{status}] {result[:50]}...")
