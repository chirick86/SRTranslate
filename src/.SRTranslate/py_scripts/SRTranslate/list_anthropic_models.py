#!/usr/bin/env python3
"""List available Claude models from the Anthropic API.  ver. 26.11.24

Usage:
    1) Put keys into CLAUDE_keys.txt near this script
    2) Run: python list_anthropic_models.py
    3) Optional: set ANTHROPIC_API_KEY to override file keys

Options:
  --raw       Print full JSON response
  --keys-file Explicit path to keys file

Output format ("- model-id" bullet lines) is parsed by the SRTranslate form
(OnModelListFetched in SRTranslate.cpp) -- keep it in sync with list_openai_models.py.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import sys
from typing import Any

import requests

MODELS_URL = "https://api.anthropic.com/v1/models"
API_VERSION = "2026-10-21"

KEY_FILE_CANDIDATES = ["CLAUDE_keys.txt"]


def fetch_models(api_key: str) -> list[dict[str, Any]]:
    """Fetch all models, following has_more/last_id pagination."""
    headers = {"x-api-key": api_key, "anthropic-version": API_VERSION}
    models: list[dict[str, Any]] = []
    params: dict[str, Any] = {"limit": 1000}
    while True:
        response = requests.get(MODELS_URL, headers=headers, params=params, timeout=30)
        response.raise_for_status()
        payload = response.json()
        models.extend(payload.get("data", []))
        if not payload.get("has_more") or not payload.get("last_id"):
            return models
        params["after_id"] = payload["last_id"]


def read_keys(key_file: Path) -> list[str]:
    lines = key_file.read_text(encoding="utf-8").splitlines()
    return [
        line.strip()
        for line in lines
        if line.strip() and not line.strip().startswith(("#", ";"))
    ]


def load_keys_from_file(script_dir: Path) -> tuple[list[str], Path | None]:
    """Load API keys from the first existing keys file near this script."""
    for file_name in KEY_FILE_CANDIDATES:
        key_file = script_dir / file_name
        if not key_file.is_file():
            continue
        try:
            return read_keys(key_file), key_file
        except OSError:
            continue
    return [], None


def fetch_models_with_first_working_key(keys: list[str]) -> tuple[list[dict[str, Any]], int]:
    """Try keys one by one and return on first successful request."""
    if not keys:
        raise RuntimeError("No API keys provided.")

    last_error = None
    for idx, key in enumerate(keys, start=1):
        try:
            return fetch_models(key), idx
        except Exception as exc:
            last_error = exc

    raise RuntimeError(f"All keys failed. Last error: {last_error}")


def print_models(models: list[dict[str, Any]]) -> None:
    # API returns newest first -- keep that order so the newest model tops the dropdown.
    if not models:
        print("No matching models found.")
        return

    print(f"Found {len(models)} model(s):")
    for model in models:
        print(f"- {model.get('id', '')}")
        display_name = model.get("display_name", "")
        if display_name:
            print(f"  display_name: {display_name}")


def main() -> int:
    parser = argparse.ArgumentParser(description="List available Anthropic Claude models")
    parser.add_argument("--raw", action="store_true", help="print raw JSON")
    parser.add_argument("--keys-file", help="explicit path to keys file")
    args = parser.parse_args()

    keys: list[str] = []
    source_info = ""

    env_key = os.getenv("ANTHROPIC_API_KEY", "").strip()
    if env_key:
        keys = [env_key]
        source_info = "ANTHROPIC_API_KEY"
    elif args.keys_file:
        keys_file = Path(args.keys_file)
        if not keys_file.is_file():
            print(f"Keys file not found or is not a file: {keys_file}", file=sys.stderr)
            return 2
        try:
            keys = read_keys(keys_file)
        except OSError as exc:
            print(f"Failed to read keys file: {exc}", file=sys.stderr)
            return 2
        source_info = str(keys_file)
    else:
        keys, detected_file = load_keys_from_file(Path(__file__).resolve().parent)
        if detected_file:
            source_info = str(detected_file)

    if not keys:
        print("No API key found.", file=sys.stderr)
        print("Set ANTHROPIC_API_KEY or create CLAUDE_keys.txt near script.", file=sys.stderr)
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

    print_models(models)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
