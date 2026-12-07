#!/usr/bin/env python3
"""List available text-capable GPT models from the OpenAI API.

Usage:
    1) Put keys into GPT_keys.txt near this script
    2) Run: python list_openai_models.py
    3) Optional: set OPENAI_API_KEY to override file keys

Options:
  --all      Show all models returned by the API (not just text-capable GPT/o-series)
  --raw      Print full JSON response
  --keys-file Explicit path to keys file
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import sys
from typing import Any

import requests

MODELS_URL = "https://api.openai.com/v1/models"

KEY_FILE_CANDIDATES = ["GPT_keys.txt"]

# Text/chat model families we care about for subtitle translation.
TEXT_MODEL_PREFIXES = ("gpt-", "chatgpt-", "o1", "o3", "o4")

# Non-text endpoints that otherwise match the prefixes above.
EXCLUDE_KEYWORDS = (
    "audio",
    "realtime",
    "image",
    "tts",
    "transcribe",
    "whisper",
    "embedding",
    "moderation",
    "dall-e",
)


def fetch_models(api_key: str) -> list[dict[str, Any]]:
    headers = {"Authorization": f"Bearer {api_key}"}
    response = requests.get(MODELS_URL, headers=headers, timeout=30)
    response.raise_for_status()
    payload = response.json()
    return payload.get("data", [])


def load_keys_from_file(script_dir: Path) -> tuple[list[str], Path | None]:
    """Load API keys from the first existing keys file near this script."""
    for file_name in KEY_FILE_CANDIDATES:
        key_file = script_dir / file_name
        if not key_file.exists() or not key_file.is_file():
            continue

        keys: list[str] = []
        try:
            lines = key_file.read_text(encoding="utf-8").splitlines()
        except OSError:
            continue

        for raw_line in lines:
            line = raw_line.strip()
            if not line or line.startswith("#") or line.startswith(";"):
                continue
            keys.append(line)

        return keys, key_file

    return [], None


def fetch_models_with_first_working_key(keys: list[str]) -> tuple[list[dict[str, Any]], int]:
    """Try keys one by one and return on first successful request."""
    if not keys:
        raise RuntimeError("No API keys provided.")

    last_error = None
    for idx, key in enumerate(keys, start=1):
        try:
            models = fetch_models(key)
            return models, idx
        except Exception as exc:
            last_error = exc

    raise RuntimeError(f"All keys failed. Last error: {last_error}")


def is_text_model(model_id: str) -> bool:
    lower = model_id.lower()
    if any(keyword in lower for keyword in EXCLUDE_KEYWORDS):
        return False
    return lower.startswith(TEXT_MODEL_PREFIXES)


def print_models(models: list[dict[str, Any]], show_all: bool) -> None:
    selected = models if show_all else [
        m for m in models if is_text_model(m.get("id", ""))]
    selected = sorted(selected, key=lambda m: m.get("id", ""))

    if not selected:
        print("No matching models found.")
        return

    print(f"Found {len(selected)} model(s):")
    for model in selected:
        model_id = model.get("id", "")
        owned_by = model.get("owned_by", "")
        print(f"- {model_id}")
        if owned_by:
            print(f"  owned_by: {owned_by}")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="List available OpenAI GPT models")
    parser.add_argument("--all", action="store_true",
                        help="show all models, not only text-capable gpt/o-series")
    parser.add_argument("--raw", action="store_true", help="print raw JSON")
    parser.add_argument("--keys-file", help="explicit path to keys file")
    args = parser.parse_args()

    keys: list[str] = []
    source_info = ""

    env_key = os.getenv("OPENAI_API_KEY", "").strip()
    if env_key:
        keys = [env_key]
        source_info = "OPENAI_API_KEY"
    else:
        if args.keys_file:
            keys_file = Path(args.keys_file)
            if not keys_file.exists() or not keys_file.is_file():
                print(
                    f"Keys file not found or is not a file: {keys_file}", file=sys.stderr)
                return 2
            try:
                lines = keys_file.read_text(encoding="utf-8").splitlines()
            except OSError as exc:
                print(f"Failed to read keys file: {exc}", file=sys.stderr)
                return 2

            keys = [
                line.strip()
                for line in lines
                if line.strip() and not line.strip().startswith("#") and not line.strip().startswith(";")
            ]
            source_info = str(keys_file)
        else:
            keys, detected_file = load_keys_from_file(
                Path(__file__).resolve().parent)
            if detected_file:
                source_info = str(detected_file)

    if not keys:
        print("No API key found.", file=sys.stderr)
        print("Set OPENAI_API_KEY or create GPT_keys.txt near script.",
              file=sys.stderr)
        return 2

    try:
        models, used_key_index = fetch_models_with_first_working_key(keys)
    except Exception as exc:
        print(f"Request failed: {exc}", file=sys.stderr)
        return 1

    print(f"Key source: {source_info}")
    print(f"Used key #: {used_key_index}")
    print(f"Endpoint: {MODELS_URL}")

    if args.raw:
        print(json.dumps({"data": models}, ensure_ascii=False, indent=2))
        return 0

    print_models(models, show_all=args.all)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
