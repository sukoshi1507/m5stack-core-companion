"""Wire protocol between the host bridge and the Core Companion firmware.

Transport: newline-delimited JSON over USB serial, 115200 8N1.
All text sent to the device is folded to ASCII and kept under strict size
limits so the ESP32 firmware can use fixed-size buffers without PSRAM.
"""
from __future__ import annotations

import json
import re
import time
import unicodedata
from dataclasses import dataclass
from typing import Iterable, Sequence

PROTOCOL_VERSION = 1
MAX_CARDS = 8
MAX_LINES = 5
LINE_WIDTH = 46
MAX_LINE_CHARS = 63
MAX_WIRE_BYTES = 12288
MAX_NEWS_ITEMS = 5
NEWS_TITLE_CHARS = 180
NEWS_BODY_CHARS = 600

LEVELS = ("info", "ok", "warn", "error")
LEVEL_ACCENTS = {
    "info": "#4cc9f0",
    "ok": "#67ea94",
    "warn": "#f2c94c",
    "error": "#ff5d5d",
}
ACCENT_RE = re.compile(r"^#[0-9a-fA-F]{6}$")

_SPECIAL_FOLD = {
    "\u2019": "'",
    "\u2018": "'",
    "\u201c": '"',
    "\u201d": '"',
    "\u2013": "-",
    "\u2014": "-",
    "\u2026": "...",
    "\u00a0": " ",
    "\u0153": "oe",
    "\u0152": "OE",
    "\u20ac": "EUR",
    "\u00b0": "",
}


def ascii_fold(text: object) -> str:
    """Return an ASCII-only rendition of *text* suitable for the device font."""
    s = str(text)
    for src, dst in _SPECIAL_FOLD.items():
        s = s.replace(src, dst)
    normalized = unicodedata.normalize("NFKD", s)
    return normalized.encode("ascii", "ignore").decode("ascii")


def clean_inline(text: object) -> str:
    return " ".join(ascii_fold(text).replace("\r", " ").replace("\n", " ").split())


def truncate_ascii(text: object, limit: int) -> str:
    """Fold to ASCII, collapse whitespace and truncate with '...' if needed."""
    s = clean_inline(text)
    if limit <= 0:
        return ""
    if len(s) <= limit:
        return s
    if limit <= 3:
        return s[:limit]
    return s[: limit - 3].rstrip() + "..."


def wrap_text(text: object, width: int = LINE_WIDTH, max_lines: int = MAX_LINES) -> list[str]:
    """Word-wrap *text* for the 320 px screen, ASCII only, max *max_lines*."""
    if width < 4 or max_lines < 1:
        return []
    s = ascii_fold(text).replace("\r", "")
    out: list[str] = []
    for para in re.split(r"\n+", s):
        para = " ".join(para.split())
        if not para:
            continue
        line = ""
        for word in para.split(" "):
            while len(word) > width:
                if line:
                    out.append(line)
                    line = ""
                out.append(word[:width])
                word = word[width:]
            if not line:
                line = word
            elif len(line) + 1 + len(word) <= width:
                line += " " + word
            else:
                out.append(line)
                line = word
        if line:
            out.append(line)

    if len(out) > max_lines:
        out = out[:max_lines]
        last = out[-1]
        if len(last) > width - 3:
            last = last[: width - 3]
        out[-1] = last.rstrip() + "..."
    else:
        out = [line[:width] for line in out]
    return out


@dataclass(frozen=True)
class NewsItem:
    """One selectable headline with the readable body shown full-screen."""

    title: str = ""
    body: str = ""

    def to_wire(self) -> dict:
        return {
            "title": truncate_ascii(self.title, NEWS_TITLE_CHARS),
            "body": truncate_ascii(self.body, NEWS_BODY_CHARS),
        }


@dataclass(frozen=True)
class Card:
    """One screen page."""

    id: str
    kind: str = "status"
    title: str = ""
    subtitle: str = ""
    lines: tuple[str, ...] = ()
    footer: str = ""
    level: str = "info"
    accent: str | None = None
    items: tuple[NewsItem, ...] = ()

    def to_wire(self) -> dict:
        level = self.level if self.level in LEVELS else "info"
        accent = self.accent if isinstance(self.accent, str) and ACCENT_RE.match(self.accent) else None
        data = {
            "id": truncate_ascii(self.id, 23) or "card",
            "kind": truncate_ascii(self.kind, 15) or "status",
            "title": truncate_ascii(self.title, 39),
            "subtitle": truncate_ascii(self.subtitle, 47),
            "lines": [truncate_ascii(line, MAX_LINE_CHARS) for line in tuple(self.lines)[:MAX_LINES]],
            "footer": truncate_ascii(self.footer, 47),
            "level": level,
        }
        if accent:
            data["accent"] = accent.lower()
        if self.items:
            data["items"] = [item.to_wire() for item in tuple(self.items)[:MAX_NEWS_ITEMS]]
        return data


def make_card(
    id: str,
    kind: str,
    title: object,
    body: object = "",
    *,
    subtitle: object = "",
    footer: object = "",
    level: str = "info",
    accent: str | None = None,
    lines: Sequence[object] | None = None,
    items: Sequence[NewsItem] | None = None,
    max_lines: int = MAX_LINES,
    width: int = LINE_WIDTH,
) -> Card:
    """Build a Card, wrapping body text or explicit lines to the screen size."""
    wrapped: list[str] = []
    if lines is None:
        wrapped = wrap_text(body, width=width, max_lines=max_lines)
    else:
        for item in lines:
            remaining = max_lines - len(wrapped)
            if remaining <= 0:
                break
            for line in wrap_text(item, width=width, max_lines=remaining):
                wrapped.append(line)

    news_items: tuple[NewsItem, ...] = ()
    if items:
        news_items = tuple(
            item if isinstance(item, NewsItem) else NewsItem(str(item), "")
            for item in tuple(items)[:MAX_NEWS_ITEMS]
        )

    return Card(
        id=str(id),
        kind=str(kind),
        title=str(title),
        subtitle=str(subtitle),
        lines=tuple(wrapped),
        footer=str(footer),
        level=level if level in LEVELS else "info",
        accent=accent if accent and ACCENT_RE.match(accent) else None,
        items=news_items,
    )


def build_state(
    cards: Iterable[Card],
    seq: int,
    updated: float | None = None,
    max_bytes: int = MAX_WIRE_BYTES,
) -> dict:
    """Return a state snapshot, dropping lowest-priority cards if too large."""
    wire = [card.to_wire() for card in list(cards)[:MAX_CARDS]]
    timestamp = int(time.time() if updated is None else updated)
    while True:
        state = {
            "type": "state",
            "v": PROTOCOL_VERSION,
            "seq": seq,
            "updated": timestamp,
            "cards": wire,
        }
        encoded = json.dumps(state, ensure_ascii=True, separators=(",", ":"))
        if len(encoded.encode("ascii")) <= max_bytes or not wire:
            return state
        wire.pop()


def encode_message(message: dict) -> bytes:
    return (json.dumps(message, ensure_ascii=True, separators=(",", ":")) + "\n").encode("ascii")
