#!/usr/bin/env python3
"""List available models from Google AI Studio (Generative Language API).

Usage:
    1) Put keys into GEMINI_keys.txt near this script
    2) Run: python list_google_models.py
    3) Optional: set GOOGLE_API_KEY to override file keys

Options:
  --all      Show all available models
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

V1_BASE = "https://generativelanguage.googleapis.com/v1"
V1BETA_BASE = "https://generativelanguage.googleapis.com/v1beta"
API_BASES = [V1_BASE, V1BETA_BASE]

KEY_FILE_CANDIDATES = ["GEMINI_keys.txt"]


def fetch_models_from_base(api_key: str, base: str) -> list[dict[str, Any]]:
    url = f"{base}/models"
    response = requests.get(url, params={"key": api_key}, timeout=30)
    response.raise_for_status()
    payload = response.json()
    return payload.get("models", [])


def merge_models(primary: list[dict[str, Any]], secondary: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Merge models by name; keep primary entry on duplicates."""
    by_name: dict[str, dict[str, Any]] = {}

    for model in primary:
        name = model.get("name", "")
        if name:
            by_name[name] = model

    for model in secondary:
        name = model.get("name", "")
        if name and name not in by_name:
            by_name[name] = model

    return list(by_name.values())


def fetch_models(api_key: str) -> tuple[list[dict[str, Any]], str]:
    """Fetch models from v1 and enrich with v1beta aliases when available."""
    last_error = None

    try:
        v1_models = fetch_models_from_base(api_key, V1_BASE)
    except requests.RequestException as exc:
        last_error = exc
        v1_models = []

    try:
        v1beta_models = fetch_models_from_base(api_key, V1BETA_BASE)
    except requests.RequestException as exc:
        if not v1_models:
            last_error = exc
        v1beta_models = []

    if v1_models and v1beta_models:
        return merge_models(v1_models, v1beta_models), f"{V1_BASE} + {V1BETA_BASE}"
    if v1_models:
        return v1_models, V1_BASE
    if v1beta_models:
        return v1beta_models, V1BETA_BASE

    raise RuntimeError(
        f"Could not fetch models from Google API. Last error: {last_error}")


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


def fetch_models_with_first_working_key(keys: list[str]) -> tuple[list[dict[str, Any]], str, int]:
    """Try keys one by one and return on first successful request."""
    if not keys:
        raise RuntimeError("No API keys provided.")

    last_error = None
    for idx, key in enumerate(keys, start=1):
        try:
            models, endpoint = fetch_models(key)
            return models, endpoint, idx
        except Exception as exc:
            last_error = exc

    raise RuntimeError(f"All keys failed. Last error: {last_error}")


def short_name(model_name: str) -> str:
    return model_name.split("/", 1)[-1]


def print_models(models: list[dict[str, Any]], show_all: bool) -> None:
    if show_all:
        selected = models
    else:
        selected = [
            m
            for m in models
            if "gemini" in m.get("name", "").lower() or "sora" in m.get("name", "").lower()
        ]

    if not selected:
        print("No matching models found.")
        print("Note: Sora is an OpenAI model and is not expected in Google AI Studio model list.")
        return

    print(f"Found {len(selected)} model(s):")
    for model in selected:
        name = model.get("name", "")
        display_name = model.get("displayName", "")
        version = model.get("version", "")
        methods = ", ".join(model.get("supportedGenerationMethods", []))
        print(f"- {short_name(name)}")
        if display_name:
            print(f"  displayName: {display_name}")
        if version:
            print(f"  version: {version}")
        if methods:
            print(f"  methods: {methods}")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="List available Google AI Studio models")
    parser.add_argument("--all", action="store_true",
                        help="show all models, not only gemini/sora")
    parser.add_argument("--raw", action="store_true", help="print raw JSON")
    parser.add_argument("--keys-file", help="explicit path to keys file")
    args = parser.parse_args()

    keys: list[str] = []
    source_info = ""

    env_key = os.getenv("GOOGLE_API_KEY", "").strip()
    if env_key:
        keys = [env_key]
        source_info = "GOOGLE_API_KEY"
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
        print("Set GOOGLE_API_KEY or create GEMINI_keys.txt near script.",
              file=sys.stderr)
        return 2

    try:
        models, endpoint, used_key_index = fetch_models_with_first_working_key(
            keys)
    except Exception as exc:
        print(f"Request failed: {exc}", file=sys.stderr)
        return 1

    print(f"Key source: {source_info}")
    print(f"Used key #: {used_key_index}")
    print(f"Endpoint: {endpoint}")

    if args.raw:
        print(json.dumps({"models": models}, ensure_ascii=False, indent=2))
        return 0

    print_models(models, show_all=args.all)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
