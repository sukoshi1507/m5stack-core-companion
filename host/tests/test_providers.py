import json
import unittest

from companion_bridge.providers import (
    NewsProvider,
    StatusProvider,
    WeatherProvider,
    parse_feed_items,
    parse_feed_titles,
    strip_html,
)

RSS_SAMPLE = b"""<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0"><channel><title>Feed</title>
<item><title>Premiere &amp; actu</title></item>
<item><title>Deuxieme titre</title></item>
</channel></rss>"""

ATOM_SAMPLE = b"""<?xml version="1.0" encoding="utf-8"?>
<feed xmlns="http://www.w3.org/2005/Atom">
  <title>Atom feed</title>
  <entry><title>Entree Atom</title></entry>
</feed>"""

RICH_RSS_SAMPLE = b"""<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0" xmlns:content="http://purl.org/rss/1.0/modules/content/"><channel><title>Rich</title>
<item>
  <title>Grand titre</title>
  <description><![CDATA[<p>Un <b>resume</b> utile &amp; lisible.</p>]]></description>
</item>
<item>
  <title>Sans resume</title>
</item>
<item>
  <title>Article HN</title>
  <description><![CDATA[<p>Article URL: <a href="https://example.org/a">https://example.org/a</a></p>
  <p>Comments URL: <a href="https://news.ycombinator.com/item?id=1">https://news.ycombinator.com/item?id=1</a></p>
  <p>Points: 42</p><p># Comments: 17</p>]]></description>
</item>
</channel></rss>"""

RICH_ATOM_SAMPLE = b"""<?xml version="1.0" encoding="utf-8"?>
<feed xmlns="http://www.w3.org/2005/Atom">
  <entry>
    <title>Atom resume</title>
    <summary type="html">&lt;p&gt;Texte &lt;em&gt;Atom&lt;/em&gt; complet.&lt;/p&gt;</summary>
  </entry>
</feed>"""


class FakeHttp:
    def __init__(self, mapping=None):
        self.mapping = mapping or {}
        self.calls = []

    def __call__(self, url, timeout=5.0):
        self.calls.append(url)
        for prefix, value in self.mapping.items():
            if url.startswith(prefix):
                if isinstance(value, Exception):
                    raise value
                return value
        raise AssertionError(f"unexpected url: {url}")


class ProviderTests(unittest.TestCase):
    def test_status_provider(self):
        provider = StatusProvider(refresh_seconds=10, hostname="machine-test")
        cards = provider.fetch(1_700_000_000)
        self.assertEqual(len(cards), 1)
        card = cards[0]
        self.assertEqual(card.id, "status")
        self.assertEqual(card.title, "ORDINATEUR")
        self.assertIn("Hote: machine-test", card.lines)
        self.assertTrue(card.lines[0].startswith(("lun", "mar", "mer", "jeu", "ven", "sam", "dim")))

    def test_weather_provider_with_coordinates(self):
        forecast = {
            "current": {
                "temperature_2m": 12.5,
                "apparent_temperature": 10.0,
                "weather_code": 61,
                "wind_speed_10m": 14.2,
            },
            "daily": {
                "temperature_2m_max": [15.0, 16.0],
                "temperature_2m_min": [8.0, 7.0],
                "precipitation_probability_max": [40, 20],
            },
        }
        http = FakeHttp({"https://api.open-meteo.com/v1/forecast": json.dumps(forecast).encode()})
        provider = WeatherProvider({"place": "Paris", "latitude": 48.85, "longitude": 2.35}, http_get=http)
        cards = provider.fetch(1_700_000_000)
        self.assertEqual(len(cards), 1)
        card = cards[0]
        self.assertEqual(card.title, "Paris")
        self.assertEqual(
            card.lines,
            (
                "Pluie faible",
                "12.5 C (ressenti 10.0 C)",
                "Vent: 14 km/h",
                "Aujourd'hui: 8/15 C, pluie 40%",
                "Demain: 7/16 C, pluie 20%",
            ),
        )
        self.assertEqual(len(http.calls), 1)
        self.assertIn("latitude=48.8500", http.calls[0])

    def test_weather_provider_geocodes_place(self):
        geo = {"results": [{"name": "Lyon", "latitude": 45.75, "longitude": 4.85}]}
        forecast = {
            "current": {
                "temperature_2m": 20.0,
                "apparent_temperature": 20.0,
                "weather_code": 0,
                "wind_speed_10m": 5.0,
            },
            "daily": {
                "temperature_2m_max": [25.0, 26.0],
                "temperature_2m_min": [15.0, 16.0],
                "precipitation_probability_max": [0, 0],
            },
        }
        http = FakeHttp(
            {
                "https://geocoding-api.open-meteo.com/v1/search": json.dumps(geo).encode(),
                "https://api.open-meteo.com/v1/forecast": json.dumps(forecast).encode(),
            }
        )
        provider = WeatherProvider({"place": "Lyon"}, http_get=http)
        card = provider.fetch(1_700_000_000)[0]
        self.assertEqual(card.title, "Lyon")
        self.assertIn("Ciel degage", card.lines)
        self.assertEqual(len(http.calls), 2)
        # Second fetch reuses the resolved coordinates.
        provider.fetch(1_700_000_100)
        self.assertEqual(len(http.calls), 3)

    def test_weather_unknown_place_raises_and_error_card(self):
        http = FakeHttp({"https://geocoding-api.open-meteo.com/v1/search": b'{"results": []}'})
        provider = WeatherProvider({"place": "Nulle-Part", "timeout_seconds": 1}, http_get=http)
        with self.assertRaises(RuntimeError):
            provider.fetch(1_700_000_000)
        self.assertIsNotNone(provider.error_card(RuntimeError("x")))

    def test_parse_feed_titles_rss_and_atom(self):
        self.assertEqual(parse_feed_titles(RSS_SAMPLE), ["Premiere & actu", "Deuxieme titre"])
        self.assertEqual(parse_feed_titles(ATOM_SAMPLE), ["Entree Atom"])

    def test_parse_feed_items_extracts_clean_bodies(self):
        items = parse_feed_items(RICH_RSS_SAMPLE)
        self.assertEqual([item.title for item in items], ["Grand titre", "Sans resume", "Article HN"])
        self.assertEqual(items[0].body, "Un resume utile & lisible.")
        self.assertEqual(items[1].body, "")
        self.assertEqual(items[2].body, "Discussion Hacker News: 42 points, 17 commentaires")

        atom_items = parse_feed_items(RICH_ATOM_SAMPLE)
        self.assertEqual(len(atom_items), 1)
        self.assertEqual(atom_items[0].title, "Atom resume")
        self.assertEqual(atom_items[0].body, "Texte Atom complet.")

    def test_strip_html_removes_scripts_and_tags(self):
        raw = "<style>x</style><p>Bonjour</p><script>alert(1)</script> le <b>monde</b>"
        self.assertEqual(strip_html(raw), "Bonjour le monde")

    def test_news_provider_exposes_reader_items(self):
        config = {"feeds": [{"name": "Rich", "url": "https://news.example/rich"}]}
        http = FakeHttp({"https://news.example/rich": RICH_RSS_SAMPLE})
        cards = NewsProvider(config, http_get=http).fetch(1_700_000_000)
        self.assertEqual(len(cards), 1)
        card = cards[0]
        self.assertEqual(len(card.items), 3)
        self.assertEqual(card.items[0].title, "Grand titre")
        self.assertIn("resume", card.items[0].body)
        wire = card.to_wire()
        self.assertEqual(len(wire["items"]), 3)
        self.assertEqual(wire["items"][0]["title"], "Grand titre")
        self.assertEqual(wire["items"][2]["body"], "Discussion Hacker News: 42 points, 17 commentaires")

    def test_news_provider_one_card_per_feed_and_fault_tolerance(self):
        http = FakeHttp(
            {
                "https://news.example/rss": RSS_SAMPLE,
                "https://news.example/atom": ATOM_SAMPLE,
                "https://news.example/broken": OSError("offline"),
            }
        )
        config = {
            "feeds": [
                {"name": "RSS Feed", "url": "https://news.example/rss"},
                {"name": "Atom Feed", "url": "https://news.example/atom"},
                {"name": "Broken", "url": "https://news.example/broken"},
            ]
        }
        cards = NewsProvider(config, http_get=http).fetch(1_700_000_000)
        self.assertEqual([card.title for card in cards], ["RSS Feed", "Atom Feed"])
        self.assertEqual(cards[0].lines[0], "Premiere & actu")
        self.assertEqual(cards[1].lines, ("Entree Atom",))

    def test_news_provider_all_broken_raises(self):
        http = FakeHttp({"https://news.example/broken": OSError("offline")})
        provider = NewsProvider({"feeds": [{"name": "Broken", "url": "https://news.example/broken"}]}, http_get=http)
        with self.assertRaises(RuntimeError):
            provider.fetch(1_700_000_000)
        self.assertIsNotNone(provider.error_card(RuntimeError("x")))


if __name__ == "__main__":
    unittest.main()
