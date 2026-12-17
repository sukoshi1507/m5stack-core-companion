"""Configuration loading and defaults for the Core Companion bridge."""
from __future__ import annotations

import copy
import json
import os
from pathlib import Path

DEFAULT_CONFIG_PATH = Path("~/.config/m5stack-core-companion/config.json")

DEFAULT_CONFIG: dict = {
    "port": "/dev/ttyACM0",
    "baudrate": 115200,
    "serial": {
        "reconnect_seconds": 1.0,
        "state_interval_seconds": 20.0,
        "ping_interval_seconds": 5.0,
    },
    "http": {
        "enabled": True,
        "host": "127.0.0.1",
        "port": 8765,
    },
    "device_http": {
        "enabled": True,
        "host": "0.0.0.0",
        "port": 8766,
        "token": "",
    },
    "status": {
        "enabled": True,
        "refresh_seconds": 30.0,
    },
    "weather": {
        "enabled": True,
        "place": "Paris",
        "latitude": None,
        "longitude": None,
        "refresh_seconds": 600.0,
        "timeout_seconds": 5.0,
    },
    "news": {
        "enabled": True,
        "refresh_seconds": 900.0,
        "timeout_seconds": 5.0,
        "feeds": [
            {"name": "Hacker News", "url": "https://hnrss.org/frontpage"},
            {"name": "Le Monde", "url": "https://www.lemonde.fr/rss/une.xml"},
        ],
    },
    "agent": {
        "card_ttl_seconds": 900.0,
        "max_cards": 2,
    },
}


def deep_merge(base: dict, override: dict) -> dict:
    """Recursively merge *override* into a copy of *base*."""
    result = copy.deepcopy(base)
    for key, value in override.items():
        if isinstance(value, dict) and isinstance(result.get(key), dict):
            result[key] = deep_merge(result[key], value)
        else:
            result[key] = copy.deepcopy(value)
    return result


def resolve_config_path(path: str | os.PathLike | None = None) -> Path | None:
    """Return the config file to use, or None if only defaults apply."""
    if path is not None:
        return Path(path).expanduser()
    env = os.environ.get("COMPANION_CONFIG")
    if env:
        return Path(env).expanduser()
    default = DEFAULT_CONFIG_PATH.expanduser()
    if default.exists():
        return default
    return None


def load_config(path: str | os.PathLike | None = None) -> dict:
    """Load config merged over defaults.

    An explicitly supplied path (argument or COMPANION_CONFIG) must exist.
    The default user config is optional.
    """
    candidate = resolve_config_path(path)
    cfg = copy.deepcopy(DEFAULT_CONFIG)
    if candidate is None:
        return cfg
    if not candidate.exists():
        if path is not None or os.environ.get("COMPANION_CONFIG"):
            raise FileNotFoundError(f"config file not found: {candidate}")
        return cfg
    with candidate.open("r", encoding="utf-8") as fh:
        loaded = json.load(fh)
    if not isinstance(loaded, dict):
        raise ValueError(f"config must be a JSON object: {candidate}")
    return deep_merge(cfg, loaded)
