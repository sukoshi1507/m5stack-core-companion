"""Data providers: host status, weather (Open-Meteo) and RSS/Atom news."""
from __future__ import annotations

import html
import json
import os
import re
import socket
import time
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
from datetime import datetime

from .protocol import (
    Card,
    LINE_WIDTH,
    NEWS_BODY_CHARS,
    NEWS_TITLE_CHARS,
    NewsItem,
    make_card,
    truncate_ascii,
)

USER_AGENT = "m5stack-core-companion/0.1 (local USB bridge)"


def default_http_get(url: str, timeout: float = 5.0) -> bytes:
    request = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    with urllib.request.urlopen(request, timeout=timeout) as response:  # noqa: S310 (fixed https endpoints)
        return response.read(512_000)


class Provider:
    """Base class for a card provider polled by the bridge."""

    id = "provider"
    refresh_seconds = 60.0

    def fetch(self, now: float) -> list[Card]:
        raise NotImplementedError

    def error_card(self, exc: Exception) -> Card | None:
        return None


class StatusProvider(Provider):
    """Local host card: date/time, hostname, load average."""

    id = "status"
    refresh_seconds = 30.0

    def __init__(self, refresh_seconds: float = 30.0, hostname: str | None = None):
        self.refresh_seconds = float(refresh_seconds)
        self.hostname = hostname or socket.gethostname()

    def fetch(self, now: float) -> list[Card]:
        dt = datetime.fromtimestamp(now)
        days = ["lun", "mar", "mer", "jeu", "ven", "sam", "dim"]
        months = ["jan", "fev", "mar", "avr", "mai", "jun", "jul", "aou", "sep", "oct", "nov", "dec"]
        try:
            load1, load5, load15 = os.getloadavg()
            load_line = f"Charge: {load1:.2f} {load5:.2f} {load15:.2f}"
        except OSError:
            load_line = "Charge: n/a"

        card = make_card(
            "status",
            "status",
            "ORDINATEUR",
            lines=[
                f"{days[dt.weekday()]} {dt.day:02d} {months[dt.month - 1]} {dt:%H:%M}",
                f"Hote: {self.hostname}",
                load_line,
            ],
            subtitle="Compagnon USB",
            footer=f"Maj {dt:%H:%M}",
            level="info",
            accent="#4cc9f0",
        )
        return [card]


WEATHER_CODES = {
    0: "Ciel degage",
    1: "Plutot degage",
    2: "Partiellement nuageux",
    3: "Couvert",
    45: "Brouillard",
    48: "Brouillard gelee",
    51: "Bruine legere",
    53: "Bruine",
    55: "Bruine dense",
    56: "Bruine gelee",
    57: "Bruine gelee dense",
    61: "Pluie faible",
    63: "Pluie moderee",
    65: "Forte pluie",
    66: "Pluie gelee faible",
    67: "Pluie gelee forte",
    71: "Neige faible",
    73: "Neige moderee",
    75: "Forte neige",
    77: "Grains de neige",
    80: "Averses faibles",
    81: "Averses moderees",
    82: "Fortes averses",
    85: "Averses de neige faibles",
    86: "Averses de neige fortes",
    95: "Orage",
    96: "Orage avec grele",
    99: "Orage avec forte grele",
}


class WeatherProvider(Provider):
    """Current weather + today/tomorrow forecast from Open-Meteo (no API key)."""

    id = "weather"
    refresh_seconds = 600.0
    GEOCODE_URL = "https://geocoding-api.open-meteo.com/v1/search"
    FORECAST_URL = "https://api.open-meteo.com/v1/forecast"

    def __init__(self, config: dict, http_get=default_http_get):
        self.place = str(config.get("place") or "Paris")
        self.latitude = config.get("latitude")
        self.longitude = config.get("longitude")
        self.refresh_seconds = float(config.get("refresh_seconds", 600.0))
        self.timeout = float(config.get("timeout_seconds", 5.0))
        self._http_get = http_get
        self._resolved: tuple[str, float, float] | None = None

    def _resolve_location(self) -> tuple[str, float, float]:
        if self.latitude is not None and self.longitude is not None:
            return self.place, float(self.latitude), float(self.longitude)
        if self._resolved is not None:
            return self._resolved
        query = urllib.parse.urlencode({"name": self.place, "count": 1, "language": "fr", "format": "json"})
        data = json.loads(self._http_get(f"{self.GEOCODE_URL}?{query}", self.timeout))
        results = data.get("results") or []
        if not results:
            raise RuntimeError(f"lieu introuvable: {self.place}")
        hit = results[0]
        name = str(hit.get("name") or self.place)
        self._resolved = (name, float(hit["latitude"]), float(hit["longitude"]))
        return self._resolved

    def fetch(self, now: float) -> list[Card]:
        place, lat, lon = self._resolve_location()
        params = urllib.parse.urlencode(
            {
                "latitude": f"{lat:.4f}",
                "longitude": f"{lon:.4f}",
                "current": "temperature_2m,apparent_temperature,weather_code,wind_speed_10m",
                "daily": "temperature_2m_max,temperature_2m_min,precipitation_probability_max",
                "timezone": "auto",
                "forecast_days": 2,
            }
        )
        data = json.loads(self._http_get(f"{self.FORECAST_URL}?{params}", self.timeout))
        current = data["current"]
        daily = data["daily"]

        code = int(current.get("weather_code", -1))
        desc = WEATHER_CODES.get(code, "Conditions variables")
        temp = float(current["temperature_2m"])
        feels = float(current["apparent_temperature"])
        wind = float(current.get("wind_speed_10m", 0.0))

        lines = [desc, f"{temp:.1f} C (ressenti {feels:.1f} C)", f"Vent: {wind:.0f} km/h"]
        try:
            for index, label in ((0, "Aujourd'hui"), (1, "Demain")):
                tmax = float(daily["temperature_2m_max"][index])
                tmin = float(daily["temperature_2m_min"][index])
                rain = daily["precipitation_probability_max"][index]
                lines.append(f"{label}: {tmin:.0f}/{tmax:.0f} C, pluie {rain}%")
        except (KeyError, IndexError, TypeError, ValueError):
            pass

        card = make_card(
            "weather",
            "weather",
            place,
            lines=lines,
            subtitle="Meteo",
            footer="Source: Open-Meteo",
            level="info",
            accent="#4cc9f0",
        )
        return [card]

    def error_card(self, exc: Exception) -> Card | None:
        return make_card(
            "weather",
            "weather",
            self.place,
            body="Meteo indisponible pour le moment.",
            subtitle="Meteo",
            footer="Erreur reseau - nouvelle tentative bientot",
            level="warn",
            accent="#f2c94c",
        )


_TAG_RE = re.compile(r"<[^>]+>")
_HN_POINTS_RE = re.compile(r"\bPoints:\s*(\d+)")
_HN_COMMENTS_RE = re.compile(r"#\s*Comments:\s*(\d+)")


def strip_html(raw: str) -> str:
    """Turn an RSS description/content fragment into plain text."""
    text = html.unescape(raw or "")
    text = re.sub(r"(?is)<(script|style)[^>]*>.*?</\1>", " ", text)
    text = re.sub(r"(?i)<br\s*/?>|</p>|</div>|</li>|</h[1-6]>", " ", text)
    text = _TAG_RE.sub(" ", text)
    text = html.unescape(text)
    return " ".join(text.split())


def _feed_item_body(title: str, raw: str) -> str:
    """Clean a feed summary; keep Hacker News metadata readable."""
    text = strip_html(raw)
    if not text or text == title:
        return ""
    if "Article URL:" in text and "Comments URL:" in text:
        points = _HN_POINTS_RE.search(text)
        comments = _HN_COMMENTS_RE.search(text)
        parts: list[str] = []
        if points:
            parts.append(f"{points.group(1)} points")
        if comments:
            parts.append(f"{comments.group(1)} commentaires")
        return "Discussion Hacker News" + (": " + ", ".join(parts) if parts else "")
    return text


def parse_feed_items(raw: bytes) -> list[NewsItem]:
    """Extract items (title + summary/content) from RSS 2.0, RSS 1.0/RDF and Atom."""
    try:
        root = ET.fromstring(raw)
    except ET.ParseError:
        text = raw.decode("utf-8", "replace")
        text = "".join(ch for ch in text if ch in "\t\n\r" or ord(ch) >= 0x20)
        root = ET.fromstring(text)

    items: list[NewsItem] = []
    seen: set[str] = set()
    for element in root.iter():
        tag = element.tag.rsplit("}", 1)[-1].lower() if isinstance(element.tag, str) else ""
        if tag not in ("item", "entry"):
            continue
        fields: dict[str, str] = {}
        for child in element:
            child_tag = child.tag.rsplit("}", 1)[-1].lower() if isinstance(child.tag, str) else ""
            if child_tag in ("title", "description", "summary", "content", "encoded") and child_tag not in fields:
                fields[child_tag] = "".join(child.itertext())
        title = " ".join(html.unescape(fields.get("title", "")).split())
        if not title or title in seen:
            continue
        seen.add(title)
        body = ""
        for key in ("description", "summary", "encoded", "content"):
            candidate = fields.get(key, "")
            if candidate:
                body = _feed_item_body(title, candidate)
                if body:
                    break
        items.append(NewsItem(title=title, body=body[:NEWS_BODY_CHARS]))
        if len(items) >= 12:
            break
    return items


def parse_feed_titles(raw: bytes) -> list[str]:
    """Extract item titles from RSS 2.0, RSS 1.0/RDF and Atom feeds."""
    return [item.title for item in parse_feed_items(raw)]


def _slug(text: str) -> str:
    slug = "".join(ch.lower() if ch.isalnum() else "-" for ch in truncate_ascii(text, 20))
    return "-".join(part for part in slug.split("-") if part) or "feed"


class NewsProvider(Provider):
    """One card per RSS/Atom feed, showing the top headlines."""

    id = "news"
    refresh_seconds = 900.0

    def __init__(self, config: dict, http_get=default_http_get):
        self.feeds = [dict(feed) for feed in config.get("feeds", []) if feed.get("url")]
        self.refresh_seconds = float(config.get("refresh_seconds", 900.0))
        self.timeout = float(config.get("timeout_seconds", 5.0))
        self._http_get = http_get

    def fetch(self, now: float) -> list[Card]:
        cards: list[Card] = []
        errors: list[str] = []
        stamp = datetime.fromtimestamp(now).strftime("%H:%M")
        for feed in self.feeds:
            name = str(feed.get("name") or "Actualites")
            url = str(feed["url"])
            try:
                feed_items = parse_feed_items(self._http_get(url, self.timeout))
                if not feed_items:
                    raise RuntimeError("flux vide")
                selected = feed_items[:5]
                # One headline per line (truncated for the card); full text for the reader.
                lines = [truncate_ascii(item.title, LINE_WIDTH) for item in selected]
                reader_items = [
                    NewsItem(
                        title=truncate_ascii(item.title, NEWS_TITLE_CHARS),
                        body=truncate_ascii(item.body, NEWS_BODY_CHARS),
                    )
                    for item in selected
                ]
                cards.append(
                    make_card(
                        f"news-{_slug(name)}",
                        "news",
                        name,
                        lines=lines,
                        items=reader_items,
                        subtitle="Actualites",
                        footer=f"Maj {stamp}",
                        level="info",
                        accent="#ff9f43",
                    )
                )
            except Exception as exc:  # one broken feed must not hide the others
                errors.append(f"{name}: {exc}")
        if not cards and errors:
            raise RuntimeError("; ".join(errors))
        return cards

    def error_card(self, exc: Exception) -> Card | None:
        return make_card(
            "news",
            "news",
            "Actualites",
            body="Flux d'actualites indisponibles pour le moment.",
            subtitle="Actualites",
            footer="Erreur reseau - nouvelle tentative bientot",
            level="warn",
            accent="#f2c94c",
        )


def build_providers(config: dict, http_get=default_http_get) -> list[Provider]:
    """Create enabled providers in display priority order."""
    providers: list[Provider] = []
    status_cfg = config.get("status", {})
    if status_cfg.get("enabled", True):
        providers.append(StatusProvider(refresh_seconds=float(status_cfg.get("refresh_seconds", 30.0))))

    weather_cfg = config.get("weather", {})
    if weather_cfg.get("enabled", True):
        providers.append(WeatherProvider(weather_cfg, http_get=http_get))

    news_cfg = config.get("news", {})
    if news_cfg.get("enabled", True) and news_cfg.get("feeds"):
        providers.append(NewsProvider(news_cfg, http_get=http_get))

    return providers
