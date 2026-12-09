"""End-to-end tests for the C++ water-hammer service and its segmented API.

These tests launch the compiled C++ HTTP server (app/cpp/water-hammer-server)
and drive it over real HTTP; they also drive the C++ CLI in fresh processes
to prove that a serialized state token survives a process switch and can be
used for repeated continuation.  The Python reference solver (solver.py) is
used as the numerical oracle for the pointwise 0.002 requirement.

Run:
    python3 -I app/test_segment_api.py -v
or via unittest discovery from /workspace:
    python3 -I -m unittest app.test_segment_api -v
"""
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.error
import urllib.parse
import urllib.request

APP_DIR = os.path.dirname(os.path.abspath(__file__))
CPP_DIR = os.path.join(APP_DIR, "cpp")
SERVER = os.path.join(CPP_DIR, "water-hammer-server")
CLI = os.path.join(CPP_DIR, "water-hammer-cli")
LIB = os.path.join(CPP_DIR, "libwaterhammer.so")
sys.path.insert(0, APP_DIR)

from solver import simulate  # noqa: E402

TOL = 0.002
PORT = int(os.environ.get("WH_E2E_PORT", "18011"))
BASE = f"http://127.0.0.1:{PORT}"


def ensure_built():
    if not (os.path.exists(SERVER) and os.path.exists(CLI) and os.path.exists(LIB)):
        subprocess.run(["make", "-C", CPP_DIR, "all"], check=True)


def http_request(path, body=None, method=None, raw_query=None):
    url = BASE + path
    if raw_query is not None:
        url += "?" + raw_query
    if body is None:
        req = urllib.request.Request(url, method=method or "GET")
    else:
        data = json.dumps(body).encode("utf-8")
        req = urllib.request.Request(
            url, data=data, headers={"Content-Type": "application/json"},
            method=method or "POST")
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            return r.status, json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read().decode("utf-8"))


def wait_health(timeout=15.0):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            with urllib.request.urlopen(BASE + "/health", timeout=2) as r:
                if r.status == 200:
                    return True
        except Exception as e:  # server still starting
            last = e
            time.sleep(0.15)
    raise RuntimeError("server did not become healthy: %r" % last)


class CppServiceTests(unittest.TestCase):
    server = None
    log = None

    @classmethod
    def setUpClass(cls):
        ensure_built()
        cls.log = open(os.path.join(CPP_DIR, "e2e_server.log"), "wb")
        cls.server = subprocess.Popen(
            [SERVER, "--port", str(PORT)],
            stdout=cls.log, stderr=subprocess.STDOUT,
            preexec_fn=lambda: os.setsid() if os.name != "nt" else None)
        wait_health()

    @classmethod
    def tearDownClass(cls):
        if cls.server and cls.server.poll() is None:
            os.killpg(os.getpgid(cls.server.pid), signal.SIGTERM)
            try:
                cls.server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                os.killpg(os.getpgid(cls.server.pid), signal.SIGKILL)
        if cls.log:
            cls.log.close()

    # ---- original contract compatibility ---------------------------------

    def test_health_and_root(self):
        st, body = http_request("/health")
        self.assertEqual(st, 200)
        self.assertEqual(body["status"], "ok")
        st, info = http_request("/")
        self.assertEqual(st, 200)
        self.assertIn("/water-hammer/segment", json.dumps(info))

    def test_original_endpoint_matches_python_oracle(self):
        for c in (0.5, 0.0, 1e-6):
            st, body = http_request(f"/water-hammer?closure_time=0.5&compliance={c}")
            self.assertEqual(st, 200, body)
            self.assertEqual(body["sample_count"], 513)
            self.assertIsInstance(body["sample_count"], int)
            self.assertEqual(len(body["times"]), 513)
            self.assertEqual(len(body["pressure"]), 513)
            self.assertEqual(len(body["volume_change"]), 513)
            ref = simulate(0.5, c)
            worst = max(abs(a - b) for a, b in zip(body["pressure"], ref["pressure"]))
            self.assertLessEqual(worst, TOL, f"C={c} worst={worst}")
            self.assertAlmostEqual(body["times"][128], 1.0, places=12)
        st, body = http_request("/water-hammer",
                                {"closure_time": 0.5, "compliance": 0.5})
        self.assertEqual(st, 200)
        self.assertLessEqual(abs(body["pressure"][128] - 0.76746), TOL)
        self.assertLessEqual(abs(body["pressure"][512] + 0.72249), TOL)
        self.assertTrue(body["accumulator_installed"])

    def test_original_validation_400(self):
        for bad_query in (
            "closure_time=0.1&compliance=0.5",
            "closure_time=0.5&compliance=5",
            "closure_time=x&compliance=0.5",
            "compliance=0.5",
        ):
            st, body = http_request("/water-hammer", raw_query=bad_query)
            self.assertEqual(st, 400, bad_query)
            self.assertIn("error", body)
        st, body = http_request("/water-hammer",
                                {"closure_time": 0.5, "compliance": "not-a-number"})
        self.assertEqual(st, 400)

    def test_unknown_path_404(self):
        st, body = http_request("/nope")
        self.assertEqual(st, 404)
        self.assertIn("error", body)

    # ---- segmented acceptance scenario 1 ----------------------------------

    def test_segmented_close_then_hold_matches_original(self):
        st, s1 = http_request("/water-hammer/segment",
                              {"compliance": 0.5, "duration": 0.5,
                               "target_flow": 0.0})
        self.assertEqual(st, 200, s1)
        self.assertEqual(s1["segment_index"], 1)
        self.assertEqual(s1["sample_count"], 65)
        self.assertEqual(s1["start_time"], 0.0)
        self.assertAlmostEqual(s1["end_time"], 0.5, places=12)
        self.assertEqual(s1["flow_policy"], "ramp")
        self.assertLessEqual(len(s1["state"]), 256 * 1024)
        raw = __import__("base64").b64decode(s1["state"])
        self.assertLessEqual(len(raw), 256 * 1024)

        # Alias path + hold expressed as mode string + checkpoint key.
        st, s2 = http_request("/water-hammer/segments",
                              {"checkpoint": s1["state"], "duration": 3.5,
                               "mode": "hold"})
        self.assertEqual(st, 200, s2)
        self.assertEqual(s2["segment_index"], 2)
        self.assertEqual(s2["sample_count"], 449)
        self.assertAlmostEqual(s2["end_time"], 4.0, places=12)
        self.assertEqual(s2["flow_policy"], "hold")
        self.assertEqual(s2["flow_end"], 0.0)

        merged_t = s1["times"] + s2["times"][1:]
        merged_p = s1["pressure"] + s2["pressure"][1:]
        merged_v = s1["volume_change"] + s2["volume_change"][1:]
        self.assertEqual(len(merged_p), 513)
        ref = simulate(0.5, 0.5)
        worst = max(abs(a - b) for a, b in zip(merged_p, ref["pressure"]))
        worst_t = max(abs(a - b) for a, b in zip(merged_t, ref["times"]))
        self.assertLessEqual(worst, TOL, f"pointwise worst={worst}")
        self.assertLessEqual(worst_t, 1e-12)
        for h, v in zip(merged_p, merged_v):
            self.assertAlmostEqual(v, 0.5 * h, places=12)

    # ---- segmented acceptance scenario 2 ----------------------------------

    def _chain_removed(self, variant):
        st, r1 = http_request("/water-hammer/segment",
                              {"compliance": 0, "duration": 0.25,
                               "target": 0.5})  # 'target' alias
        self.assertEqual(st, 200, r1)
        if variant == "A":
            req2 = {"state_token": r1["state"], "duration": 0.25,
                     "target_flow": 0.0}
        else:
            req2 = {"state_token": r1["state"], "duration": 0.25,
                     "hold": True}
        st, r2 = http_request("/segment", req2)  # short alias path
        self.assertEqual(st, 200, r2)
        st, r3 = http_request("/segments",
                             {"next_state": r2["state"], "duration": 1.625,
                              "hold_flow": True})
        self.assertEqual(st, 200, r3)
        self.assertAlmostEqual(r3["end_time"], 2.125, places=12)
        return r1, r2, r3

    def test_removed_accumulator_branch_A_close(self):
        _, _, r3 = self._chain_removed("A")
        self.assertLessEqual(abs(r3["pressure"][-1] - 0.5), TOL)
        self.assertAlmostEqual(r3["flow_end"], 0.0, places=12)
        self.assertTrue(all(v == 0.0 for v in r3["volume_change"]))

    def test_removed_accumulator_branch_B_hold(self):
        _, _, r3 = self._chain_removed("B")
        self.assertLessEqual(abs(r3["pressure"][-1] - 0.0), TOL)
        self.assertAlmostEqual(r3["flow_end"], 0.5, places=12)

    # ---- state robustness and validation ----------------------------------

    def test_truncated_and_garbage_state_are_4xx(self):
        st, r1 = http_request("/water-hammer/segment",
                              {"compliance": 0.0, "duration": 0.25,
                               "target_flow": 0.5})
        token = r1["state"]
        bad_tokens = [
            "",
            "garbage-not-a-state",
            token[: len(token) // 2],
            token[:-16],
            token + "x",
        ]
        for bad in bad_tokens:
            st, body = http_request("/water-hammer/segment",
                                    {"state": bad, "duration": 0.25,
                                     "hold": True})
            self.assertIn(st, (400, 422), f"token prefix={bad[:12]!r} status={st}")
            self.assertIn("error", body)

    def test_segment_validation_errors(self):
        bad_requests = [
            ({"compliance": 2.0, "duration": 0.25, "target_flow": 0.0}, "C>1"),
            ({"compliance": 0.5, "duration": 0.1, "target_flow": 0.0}, "non-grid"),
            ({"compliance": 0.5, "duration": 0.25, "target_flow": -1}, "neg target"),
            ({"compliance": 0.5}, "no duration"),
            ({"duration": 0.25, "target_flow": 0.0}, "no compliance/state"),
            ({"compliance": 0.5, "duration": 16.125, "target_flow": 0.0}, "over 16"),
        ]
        for body, label in bad_requests:
            st, resp = http_request("/water-hammer/segment", body)
            self.assertEqual(st, 400, f"{label}: {st} {resp}")
            self.assertIn("error", resp)
        # Cumulative cap across a real chain: one segment to 16 then one more.
        st, big = http_request("/water-hammer/segment",
                               {"compliance": 0.0, "duration": 16, "hold": True})
        self.assertEqual(st, 200, big)
        st, over = http_request("/water-hammer/segment",
                                {"state": big["state"], "duration": 0.0078125,
                                 "hold": True})
        self.assertEqual(st, 400, over)

    def test_malformed_json_body_400(self):
        req = urllib.request.Request(
            BASE + "/water-hammer/segment", data=b"{not json",
            headers={"Content-Type": "application/json"}, method="POST")
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                self.fail("expected 400, got %s" % r.status)
        except urllib.error.HTTPError as e:
            self.assertEqual(e.code, 400)

    def test_get_segment_with_query_and_encoded_state(self):
        # First segment entirely via query string (numbers arrive as strings).
        q = urllib.parse.urlencode(
            {"compliance": "0", "duration": "0.25", "target_flow": "0.5"})
        st, r1 = http_request("/water-hammer/segment", raw_query=q)
        self.assertEqual(st, 200, r1)
        self.assertEqual(r1["sample_count"], 33)
        # Continuation via GET with the long base64 state URL-encoded.
        q2 = urllib.parse.urlencode(
            {"state": r1["state"], "duration": "0.25", "hold": "true"})
        st, r2 = http_request("/water-hammer/segments", raw_query=q2)
        self.assertEqual(st, 200, r2)
        self.assertAlmostEqual(r2["end_time"], 0.5, places=12)
        self.assertAlmostEqual(r2["pressure"][-1], 0.5, places=9)


class CliProcessSwitchTests(unittest.TestCase):
    """Drive the CLI in fresh processes; the state token is the only link."""

    @classmethod
    def setUpClass(cls):
        ensure_built()
        cls.tmp = tempfile.mkdtemp(prefix="wh-cli-")

    def _run_cli(self, *args):
        p = subprocess.run([CLI, *args], capture_output=True, text=True,
                           timeout=120)
        self.assertEqual(p.returncode, 0,
                         f"cli failed: {' '.join(args)}\n{p.stderr}")
        return json.loads(p.stdout)

    def test_cross_process_chain_both_branches(self):
        for variant, expected in (("A", 0.5), ("B", 0.0)):
            first = self._run_cli("first", "--compliance", "0",
                                  "--duration", "0.25", "--target", "0.5")
            self.assertLessEqual(len(first["state"]), 256 * 1024)
            state_file = os.path.join(self.tmp, f"state_{variant}.b64")
            with open(state_file, "w") as f:
                f.write(first["state"])
            if variant == "A":
                second = self._run_cli("continue", "--state-file", state_file,
                                       "--duration", "0.25", "--target", "0")
            else:
                second = self._run_cli("continue", "--state-file", state_file,
                                       "--duration", "0.25", "--hold")
            with open(state_file, "w") as f:
                f.write(second["state"])
            third = self._run_cli("continue", "--state-file", state_file,
                                  "--duration", "1.625", "--hold")
            self.assertAlmostEqual(third["end_time"], 2.125, places=12)
            self.assertLessEqual(abs(third["pressure"][-1] - expected), TOL)

    def test_cli_full_matches_oracle(self):
        out = self._run_cli("full", "--closure-time", "0.5",
                            "--compliance", "0.5")
        ref = simulate(0.5, 0.5)
        worst = max(abs(a - b) for a, b in zip(out["pressure"], ref["pressure"]))
        self.assertLessEqual(worst, TOL)

    def test_cli_rejects_truncated_state(self):
        first = self._run_cli("first", "--compliance", "0",
                              "--duration", "0.5", "--target", "0")
        bad = first["state"][: len(first["state"]) // 3]
        p = subprocess.run([CLI, "continue", "--state", bad,
                           "--duration", "0.25", "--hold"],
                          capture_output=True, text=True)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("error", p.stderr)


class CABIlinkTests(unittest.TestCase):
    """The shared library exposes the C ABI the bench can link against."""

    def test_ctypes_segment_call(self):
        import ctypes
        lib = ctypes.CDLL(LIB)
        lib.wh_segment_json.argtypes = [ctypes.c_char_p,
                                        ctypes.POINTER(ctypes.c_int)]
        lib.wh_segment_json.restype = ctypes.c_void_p
        lib.wh_free.argtypes = [ctypes.c_void_p]
        lib.wh_version.argtypes = []
        lib.wh_version.restype = ctypes.c_char_p
        status = ctypes.c_int(0)
        ptr = lib.wh_segment_json(
            b'{"compliance":0,"duration":0.25,"target_flow":0.5}',
            ctypes.byref(status))
        self.assertEqual(status.value, 200)
        self.assertTrue(ptr)
        raw = ctypes.string_at(ptr)
        lib.wh_free(ptr)
        body = json.loads(raw.decode())
        self.assertEqual(body["sample_count"], 33)  # 0..0.25 at 1/128
        self.assertIn("state", body)
        ver = lib.wh_version()
        self.assertIn(b"water-hammer", ver)


if __name__ == "__main__":
    unittest.main(verbosity=2)
