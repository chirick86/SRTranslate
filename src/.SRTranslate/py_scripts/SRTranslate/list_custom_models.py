#!/usr/bin/env python3
"""List available models from a custom OpenAI-compatible AI aggregator (aitunnel.ru by
default, or any other endpoint such as airouter.io -- anything exposing the standard
GET {base_url}/models route).

Usage:
    1) Put keys into CUSTOM_keys.txt near this script
    2) Run: python list_custom_models.py
    3) Optional: set CUSTOM_API_KEY / CUSTOM_API_URL to override file keys / the default endpoint

Options:
  --all         Show all models returned by the API (no filtering)
  --raw         Print full JSON response
  --keys-file   Explicit path to keys file
  --base-url    Endpoint base URL (default: https://api.aitunnel.ru/v1, or $CUSTOM_API_URL)
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import sys
from typing import Any

import requests

DEFAULT_BASE_URL = "https://api.aitunnel.ru/v1"

KEY_FILE_CANDIDATES = ["CUSTOM_keys.txt"]


def _normalize_base_url(base_url: str) -> str:
    """Strips a trailing /chat/completions (and trailing slashes) -- some aggregators (e.g.
    OpenRouter) quote the full chat-completions endpoint URL in their docs rather than a bare
    base_url, and a user may paste that in as-is. Without this, appending /models to it would
    hit a nonexistent .../chat/completions/models path instead of the real listing endpoint.
    """
    base = base_url.rstrip("/")
    if base.endswith("/chat/completions"):
        base = base[: -len("/chat/completions")]
    return base


def fetch_models(api_key: str, base_url: str) -> list[dict[str, Any]]:
    url = _normalize_base_url(base_url) + "/models"
    headers = {"Authorization": f"Bearer {api_key}"}
    response = requests.get(url, headers=headers, timeout=30)
    response.raise_for_status()
    payload = response.json()

    # Standard OpenAI-style {"data": [{"id": ...}, ...]} -- what airouter.io/aitunnel.ru's own
    # /v1/models both return. Fall back to treating a plain {model_id: {...}} mapping (e.g.
    # aitunnel's separate public catalog format) as a model list too, in case base_url ever
    # points at that shape instead.
    if isinstance(payload, dict) and "data" in payload:
        return payload.get("data", [])
    if isinstance(payload, dict):
        return [{"id": model_id, **(info if isinstance(info, dict) else {})}
                for model_id, info in payload.items()]
    if isinstance(payload, list):
        return payload
    return []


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


def fetch_models_with_first_working_key(keys: list[str], base_url: str) -> tuple[list[dict[str, Any]], int]:
    """Try keys one by one and return on first successful request."""
    if not keys:
        raise RuntimeError("No API keys provided.")

    last_error = None
    for idx, key in enumerate(keys, start=1):
        try:
            models = fetch_models(key, base_url)
            return models, idx
        except Exception as exc:
            last_error = exc

    raise RuntimeError(f"All keys failed. Last error: {last_error}")


def print_models(models: list[dict[str, Any]]) -> None:
    selected = sorted(models, key=lambda m: str(m.get("id", "")))

    if not selected:
        print("No matching models found.")
        return

    print(f"Found {len(selected)} model(s):")
    for model in selected:
        model_id = model.get("id", "")
        owned_by = model.get("owned_by") or model.get("provider", "")
        print(f"- {model_id}")
        if owned_by:
            print(f"  owned_by: {owned_by}")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="List available models from a custom OpenAI-compatible aggregator")
    parser.add_argument("--all", action="store_true",
                        help="show all models (kept for interface parity with the other list_*_models scripts)")
    parser.add_argument("--raw", action="store_true", help="print raw JSON")
    parser.add_argument("--keys-file", help="explicit path to keys file")
    parser.add_argument("--base-url", help="endpoint base URL (default: %(default)s)",
                        default=None)
    args = parser.parse_args()

    base_url = args.base_url or os.getenv("CUSTOM_API_URL", "").strip() or DEFAULT_BASE_URL

    keys: list[str] = []
    source_info = ""

    env_key = os.getenv("CUSTOM_API_KEY", "").strip()
    if env_key:
        keys = [env_key]
        source_info = "CUSTOM_API_KEY"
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
        print("Set CUSTOM_API_KEY or create CUSTOM_keys.txt near script.",
              file=sys.stderr)
        return 2

    try:
        models, used_key_index = fetch_models_with_first_working_key(keys, base_url)
    except Exception as exc:
        print(f"Request failed: {exc}", file=sys.stderr)
        return 1

    print(f"Key source: {source_info}")
    print(f"Used key #: {used_key_index}")
    print(f"Endpoint: {_normalize_base_url(base_url)}/models")

    if args.raw:
        print(json.dumps({"data": models}, ensure_ascii=False, indent=2))
        return 0

    print_models(models)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
