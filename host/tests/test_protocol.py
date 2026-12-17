import json
import unittest

from companion_bridge.protocol import (
    MAX_CARDS,
    MAX_NEWS_ITEMS,
    MAX_WIRE_BYTES,
    NEWS_BODY_CHARS,
    NEWS_TITLE_CHARS,
    NewsItem,
    ascii_fold,
    build_state,
    make_card,
    truncate_ascii,
    wrap_text,
)


class ProtocolTests(unittest.TestCase):
    def test_ascii_fold_removes_accents_and_symbols(self):
        text = ascii_fold("Météo — déjà l’été, 12 °C, 3 €, cœur")
        self.assertEqual(text, "Meteo - deja l'ete, 12 C, 3 EUR, coeur")

    def test_truncate_ascii(self):
        self.assertEqual(truncate_ascii("  hello\n  world  ", 20), "hello world")
        self.assertEqual(truncate_ascii("abcdefghij", 7), "abcd...")
        self.assertEqual(truncate_ascii("abcdefghij", 3), "abc")

    def test_wrap_text_respects_width_and_lines(self):
        text = "Un texte assez long pour necessiter plusieurs lignes sur un ecran de 320 pixels."
        lines = wrap_text(text, width=24, max_lines=3)
        self.assertLessEqual(len(lines), 3)
        for line in lines:
            self.assertLessEqual(len(line), 24)
        self.assertTrue(lines[-1].endswith("..."))

    def test_wrap_text_long_word_and_paragraphs(self):
        lines = wrap_text("A" * 25 + "\n\ncourt", width=10, max_lines=5)
        self.assertEqual(lines[:3], ["AAAAAAAAAA", "AAAAAAAAAA", "AAAAA"])
        self.assertIn("court", lines)

    def test_make_card_clips_fields(self):
        card = make_card(
            "x" * 40,
            "kind" * 10,
            "t" * 60,
            "line " * 100,
            subtitle="s" * 80,
            footer="f" * 80,
            level="bogus",
            accent="red",
        )
        wire = card.to_wire()
        self.assertLessEqual(len(wire["id"]), 23)
        self.assertLessEqual(len(wire["kind"]), 15)
        self.assertLessEqual(len(wire["title"]), 39)
        self.assertLessEqual(len(wire["subtitle"]), 47)
        self.assertLessEqual(len(wire["footer"]), 47)
        self.assertEqual(wire["level"], "info")
        self.assertNotIn("accent", wire)
        self.assertLessEqual(len(wire["lines"]), 5)
        for line in wire["lines"]:
            self.assertLessEqual(len(line), 63)

    def test_make_card_explicit_lines_and_accent(self):
        card = make_card("id", "news", "Titre", lines=["un", "deux"], accent="#AABBCC")
        wire = card.to_wire()
        self.assertEqual(wire["lines"], ["un", "deux"])
        self.assertEqual(wire["accent"], "#aabbcc")

    def test_card_items_are_ascii_and_bounded(self):
        items = [
            NewsItem(title="Titre " + str(i) + " " + "é" * 30, body="Corps " + "x" * (NEWS_BODY_CHARS + 50))
            for i in range(MAX_NEWS_ITEMS + 2)
        ]
        card = make_card("news", "news", "Flux", lines=["Une"], items=items)
        wire = card.to_wire()
        self.assertEqual(len(wire["items"]), MAX_NEWS_ITEMS)
        for item in wire["items"]:
            self.assertLessEqual(len(item["title"]), NEWS_TITLE_CHARS)
            self.assertLessEqual(len(item["body"]), NEWS_BODY_CHARS)
            item["title"].encode("ascii")
            item["body"].encode("ascii")
        self.assertTrue(wire["items"][0]["title"].startswith("Titre 0 "))
        self.assertNotIn("items", make_card("x", "status", "Sans").to_wire())

    def test_build_state_caps_cards_and_byte_size(self):
        cards = [make_card(f"c{i}", "news", f"Titre {i}", "contenu " * 20) for i in range(20)]
        state = build_state(cards, seq=1, updated=123)
        self.assertEqual(state["type"], "state")
        self.assertEqual(state["seq"], 1)
        self.assertEqual(state["updated"], 123)
        self.assertEqual(len(state["cards"]), MAX_CARDS)
        encoded = json.dumps(state, separators=(",", ":")).encode()
        self.assertLessEqual(len(encoded), MAX_WIRE_BYTES)

        small = build_state(cards, seq=2, updated=123, max_bytes=700)
        self.assertLess(len(small["cards"]), MAX_CARDS)
        self.assertEqual(small["cards"][0]["id"], "c0")
        self.assertLessEqual(len(json.dumps(small, separators=(",", ":")).encode()), 700)


if __name__ == "__main__":
    unittest.main()
