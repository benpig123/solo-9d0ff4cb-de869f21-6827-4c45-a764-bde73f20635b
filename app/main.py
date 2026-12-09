"""HTTP API for the dimensionless 1-D water-hammer trial calculation.

Zero third-party dependencies: implemented with the Python standard library
(http.server), so the container image only needs the base Python runtime.

Endpoints
---------
GET  /health                        liveness probe
GET  /                              service description and input ranges
GET  /water-hammer?closure_time=&compliance=
POST /water-hammer   JSON body: {"closure_time": ..., "compliance": ...}

Inputs
------
closure_time : valve closure duration, 0.25 .. 1
compliance   : accumulator compliance, 1e-6 .. 1; 0 removes the accumulator
"""
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

from solver import SAMPLES, T_END, OUTPUT_DT, simulate

CLOSURE_MIN, CLOSURE_MAX = 0.25, 1.0
COMPLIANCE_MIN, COMPLIANCE_MAX = 1e-6, 1.0


def validate(raw_tc, raw_c):
    if raw_tc is None or raw_c is None:
        return None, "parameters 'closure_time' and 'compliance' are required"
    try:
        tc = float(raw_tc)
        c = float(raw_c)
    except (TypeError, ValueError):
        return None, "'closure_time' and 'compliance' must be numbers"
    if not (CLOSURE_MIN <= tc <= CLOSURE_MAX):
        return None, f"'closure_time' must be within [{CLOSURE_MIN}, {CLOSURE_MAX}]"
    # 0 is the explicit "accumulator removed" flag
    if not (c == 0.0 or COMPLIANCE_MIN <= c <= COMPLIANCE_MAX):
        return None, (f"'compliance' must be 0 (removed) or within "
                      f"[{COMPLIANCE_MIN:g}, {COMPLIANCE_MAX}]")
    return (tc, c), None


def build_response(tc, c):
    result = simulate(tc, c)
    return {
        "closure_time": tc,
        "compliance": c,
        "accumulator_installed": c > 0.0,
        "time_window": [0.0, T_END],
        "time_step": OUTPUT_DT,
        "sample_count": SAMPLES,
        "times": result["times"],
        "pressure": result["pressure"],
        "volume_change": result["volume_change"],
        "max_pressure_reading": result["max_pressure_reading"],
        "peak_pressure": result["peak_pressure"],
    }


class Handler(BaseHTTPRequestHandler):
    server_version = "WaterHammerAPI/1.0"

    def _send_json(self, payload, status=200):
        body = json.dumps(payload).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):  # quiet, structured access log
        pass

    def do_GET(self):
        parsed = urlparse(self.path)
        if parsed.path == "/health":
            self._send_json({"status": "ok"})
            return
        if parsed.path == "/":
            self._send_json({
                "service": "dimensionless-1d-water-hammer",
                "description": "Linear water-hammer trial calculation with an "
                               "optional valve-end accumulator (method of "
                               "characteristics, frictionless).",
                "endpoint": "/water-hammer",
                "inputs": {
                    "closure_time": {"range": [CLOSURE_MIN, CLOSURE_MAX]},
                    "compliance": {"range": [COMPLIANCE_MIN, COMPLIANCE_MAX],
                                   "special": "0 means accumulator removed"},
                },
                "output": {
                    "time_window": [0.0, T_END],
                    "time_step": OUTPUT_DT,
                    "sample_count": SAMPLES,
                    "series": ["pressure", "volume_change"],
                },
            })
            return
        if parsed.path == "/water-hammer":
            qs = parse_qs(parsed.query)
            params, err = validate(qs.get("closure_time", [None])[0],
                                   qs.get("compliance", [None])[0])
            if err:
                self._send_json({"error": err}, status=400)
                return
            tc, c = params
            self._send_json(build_response(tc, c))
            return
        self._send_json({"error": f"unknown path {parsed.path}"}, status=404)

    def do_POST(self):
        parsed = urlparse(self.path)
        if parsed.path != "/water-hammer":
            self._send_json({"error": f"unknown path {parsed.path}"}, status=404)
            return
        try:
            length = int(self.headers.get("Content-Length", 0))
            payload = json.loads(self.rfile.read(length) or b"{}")
            if not isinstance(payload, dict):
                raise ValueError
        except (ValueError, json.JSONDecodeError):
            self._send_json({"error": "request body must be a JSON object"},
                            status=400)
            return
        params, err = validate(payload.get("closure_time"),
                               payload.get("compliance"))
        if err:
            self._send_json({"error": err}, status=400)
            return
        tc, c = params
        self._send_json(build_response(tc, c))


def create_server(host="0.0.0.0", port=8000):
    return ThreadingHTTPServer((host, port), Handler)


if __name__ == "__main__":
    import os
    port = int(os.environ.get("PORT", "8000"))
    server = create_server(port=port)
    print(f"water-hammer API listening on 0.0.0.0:{port}", flush=True)
    server.serve_forever()
