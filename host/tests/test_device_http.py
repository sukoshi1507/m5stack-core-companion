import json
import unittest
import urllib.error
import urllib.request

from companion_bridge.server import DeviceServer


class DeviceHttpTests(unittest.TestCase):
    def setUp(self):
        self.events = []
        self.state = {
            "type": "state",
            "v": 1,
            "seq": 7,
            "updated": 123,
            "cards": [{"id": "news", "kind": "news", "items": [{"title": "T", "body": "B"}]}],
        }
        self.server = DeviceServer(
            state_provider=lambda: self.state,
            on_event=self.events.append,
            host="127.0.0.1",
            port=0,
            token="secret",
        )
        self.port = self.server.start()
        self.base = f"http://127.0.0.1:{self.port}"

    def tearDown(self):
        self.server.stop()

    def _request(self, path, *, method="GET", body=None, token=None):
        headers = {}
        if token is not None:
            headers["X-Companion-Token"] = token
        data = None
        if body is not None:
            data = json.dumps(body).encode("utf-8")
            headers["Content-Type"] = "application/json"
        req = urllib.request.Request(self.base + path, data=data, headers=headers, method=method)
        try:
            with urllib.request.urlopen(req, timeout=3) as resp:
                return resp.status, resp.read()
        except urllib.error.HTTPError as exc:
            body = exc.read()
            exc.close()
            return exc.code, body

    def test_health_is_open(self):
        status, body = self._request("/health")
        self.assertEqual(status, 200)
        self.assertTrue(json.loads(body)["ok"])

    def test_state_requires_token_and_supports_seq_204(self):
        status, _ = self._request("/state")
        self.assertEqual(status, 401)
        status, body = self._request("/state", token="wrong")
        self.assertEqual(status, 401)
        status, body = self._request("/state", token="secret")
        self.assertEqual(status, 200)
        payload = json.loads(body)
        self.assertEqual(payload["seq"], 7)
        self.assertEqual(payload["cards"][0]["items"][0]["title"], "T")
        status, body = self._request("/state?seq=7", token="secret")
        self.assertEqual(status, 204)
        self.assertEqual(body, b"")

    def test_event_requires_token_and_is_forwarded(self):
        payload = {"type": "event", "name": "action", "id": "refresh"}
        status, _ = self._request("/event", method="POST", body=payload)
        self.assertEqual(status, 401)
        status, body = self._request("/event", method="POST", body=payload, token="secret")
        self.assertEqual(status, 200)
        self.assertTrue(json.loads(body)["ok"])
        self.assertEqual(self.events, [payload])
        status, _ = self._request("/event", method="POST", body={"type": "nope"}, token="secret")
        self.assertEqual(status, 400)


if __name__ == "__main__":
    unittest.main()
