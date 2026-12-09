"""End-to-end HTTP API tests against the real stdlib server (no mocking)."""
import json
import os
import sys
import threading
import unittest
import urllib.error
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from main import create_server  # noqa: E402

PORT = 8011
BASE = f"http://127.0.0.1:{PORT}"


class ApiTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = create_server(port=PORT)
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def _get(self, path):
        with urllib.request.urlopen(BASE + path) as r:
            return r.status, json.loads(r.read())

    def _post(self, body):
        req = urllib.request.Request(
            BASE + "/water-hammer",
            data=json.dumps(body).encode(),
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        try:
            with urllib.request.urlopen(req) as r:
                return r.status, json.loads(r.read())
        except urllib.error.HTTPError as e:
            return e.code, json.loads(e.read())

    def test_health(self):
        status, body = self._get("/health")
        self.assertEqual(status, 200)
        self.assertEqual(body["status"], "ok")

    def test_get_benchmark(self):
        status, body = self._get("/water-hammer?closure_time=0.5&compliance=0.5")
        self.assertEqual(status, 200)
        self.assertEqual(body["sample_count"], 513)
        i1, i4 = 128, 512
        self.assertLessEqual(abs(body["pressure"][i1] - 0.76746), 0.002)
        self.assertLessEqual(abs(body["pressure"][i4] - (-0.72249)), 0.002)

    def test_post_removed(self):
        status, body = self._post({"closure_time": 0.5, "compliance": 0})
        self.assertEqual(status, 200)
        self.assertFalse(body["accumulator_installed"])
        self.assertLessEqual(abs(body["pressure"][512] + 1.0), 0.002)

    def test_validation_errors(self):
        for bad in (
            {"closure_time": 0.1, "compliance": 0.5},
            {"closure_time": 0.5, "compliance": 5.0},
            {"closure_time": "x", "compliance": 0.5},
            {"closure_time": 0.5},
        ):
            status, body = self._post(bad)
            self.assertEqual(status, 400, bad)
            self.assertIn("error", body)

    def test_unknown_path(self):
        try:
            self._get("/nope")
            self.fail("expected 404")
        except urllib.error.HTTPError as e:
            self.assertEqual(e.code, 404)


if __name__ == "__main__":
    unittest.main(verbosity=2)
