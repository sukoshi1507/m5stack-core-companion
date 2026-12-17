"""Thread-safe in-memory store for agent / OpenCode / Claude cards."""
from __future__ import annotations

import threading
import time
from dataclasses import dataclass

from .protocol import ACCENT_RE, LEVELS, MAX_LINES, Card, make_card, truncate_ascii


@dataclass
class _Entry:
    card: Card
    seq: int
    updated_at: float
    expires_at: float


class CardStore:
    """Stores cards pushed over the local HTTP API with an optional TTL."""

    def __init__(self, default_ttl: float = 900.0, clock=time.time):
        self.default_ttl = float(default_ttl)
        self._clock = clock
        self._lock = threading.RLock()
        self._entries: dict[str, _Entry] = {}
        self._counter = 0

    def _now(self) -> float:
        return float(self._clock())

    def _purge_locked(self, now: float) -> None:
        expired = [key for key, entry in self._entries.items() if entry.expires_at <= now]
        for key in expired:
            del self._entries[key]

    def put(self, payload: dict) -> Card:
        if not isinstance(payload, dict):
            raise ValueError("payload must be a JSON object")

        source = truncate_ascii(payload.get("source") or "agent", 23) or "agent"
        card_id = truncate_ascii(payload.get("id") or source, 23) or source

        ttl_raw = payload.get("ttl", self.default_ttl)
        try:
            ttl = float(ttl_raw)
        except (TypeError, ValueError):
            ttl = self.default_ttl
        ttl = min(86400.0, max(5.0, ttl))

        title = payload.get("title") or source.upper()
        subtitle = payload.get("subtitle")
        if subtitle is None:
            subtitle = "Agent"

        level = payload.get("level") if payload.get("level") in LEVELS else "info"
        accent = payload.get("accent")
        if not isinstance(accent, str) or not ACCENT_RE.match(accent):
            accent = None

        lines_spec = payload.get("lines")
        body = payload.get("body")
        if body is None:
            body = payload.get("message") or ""
        lines: list[str] | None = None
        if isinstance(lines_spec, list):
            lines = [str(item) for item in lines_spec]

        footer = payload.get("footer")
        if footer is None:
            footer = f"{source} - maj"

        card = make_card(
            card_id,
            "agent",
            title,
            body,
            subtitle=subtitle,
            footer=footer,
            level=level,
            accent=accent,
            lines=lines,
            max_lines=MAX_LINES,
        )

        with self._lock:
            now = self._now()
            self._purge_locked(now)
            self._counter += 1
            self._entries[card_id] = _Entry(
                card=card,
                seq=self._counter,
                updated_at=now,
                expires_at=now + ttl,
            )
        return card

    def remove(self, card_id: str) -> bool:
        with self._lock:
            return self._entries.pop(str(card_id), None) is not None

    def clear_latest(self) -> str | None:
        with self._lock:
            now = self._now()
            self._purge_locked(now)
            if not self._entries:
                return None
            newest = max(self._entries.values(), key=lambda entry: entry.seq)
            del self._entries[newest.card.id]
            return newest.card.id

    def cards(self) -> list[Card]:
        with self._lock:
            now = self._now()
            self._purge_locked(now)
            entries = sorted(self._entries.values(), key=lambda entry: entry.seq, reverse=True)
            return [entry.card for entry in entries]

    def count(self) -> int:
        with self._lock:
            self._purge_locked(self._now())
            return len(self._entries)
