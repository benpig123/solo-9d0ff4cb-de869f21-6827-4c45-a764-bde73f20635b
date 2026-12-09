// Native acceptance tests for the C++ water-hammer core.
// Build: make test   (runs this binary; exits non-zero on the first failure).
//
// Covers the task's quantitative acceptance criteria:
//   * /water-hammer-compatible full run: tc=0.5, C=0.5 benchmarks; C=0 and
//     C=1e-6 behaviour; 513-point 1/128 grid; V = C*h.
//   * Segmented trial (0.5 linear close -> hold to 4) vs the original
//     interface, pointwise <= 0.002 (here: effectively bit-identical).
//   * Accumulator removed: 0.25 -> flow 0.5; at 0.5 close fully or hold 0.5;
//     fixed thereafter; h(2.125) == 0.5 / 0 within 0.002.
//   * State token <= 256 KiB; round-trip through the codec (the same code
//     path used when a new process loads the token); truncated tokens throw.
//   * Validation 4xx-equivalent errors; cumulative 16 cap.
//   * C ABI smoke test (wh_full_json / wh_segment_json).
#include "waterhammer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

using namespace wh;

static int g_failures = 0;
static int g_checks = 0;

static void check(bool cond, const std::string& what) {
    ++g_checks;
    if (cond) {
        std::cout << "  ok   " << what << "\n";
    } else {
        ++g_failures;
        std::cout << "  FAIL " << what << "\n";
    }
}

static bool closeTo(double a, double b, double tol) {
    return std::isfinite(a) && std::fabs(a - b) <= tol;
}

static int idxAt(double t) { return (int)std::llround(t / OUTPUT_DT); }

static SegmentSpec ramp(int units, double target) {
    SegmentSpec s;
    s.units = units;
    s.hold = false;
    s.has_target = true;
    s.target_flow = target;
    return s;
}
static SegmentSpec hold(int units) {
    SegmentSpec s;
    s.units = units;
    s.hold = true;
    s.has_target = false;
    return s;
}

// Concatenate per-segment series, dropping duplicated boundary samples.
static void concatSeries(const std::vector<SegmentResult>& segs, Series& out) {
    for (size_t si = 0; si < segs.size(); ++si) {
        const Series& s = segs[si].series;
        size_t skip = (si == 0) ? 0 : 1;
        for (size_t i = skip; i < s.times.size(); ++i) {
            out.times.push_back(s.times[i]);
            out.pressure.push_back(s.pressure[i]);
            out.volume_change.push_back(s.volume_change[i]);
            out.valve_flow.push_back(s.valve_flow[i]);
        }
    }
}

static void testOriginalContract() {
    std::cout << "[1] original /water-hammer contract\n";
    FullResult r = simulateOriginal(0.5, 0.5);
    check(r.times.size() == OUTPUT_SAMPLES_FULL, "513 samples");
    check(r.pressure.size() == OUTPUT_SAMPLES_FULL, "pressure length 513");
    check(r.volume_change.size() == OUTPUT_SAMPLES_FULL, "volume length 513");
    check(closeTo(r.times[0], 0.0, 1e-15), "t0 == 0");
    check(closeTo(r.times.back(), 4.0, 1e-15), "t_last == 4");
    check(closeTo(r.times[1] - r.times[0], OUTPUT_DT, 1e-15), "step 1/128");
    check(r.pressure[0] == 0.0 && r.volume_change[0] == 0.0, "initial h=V=0");
    check(closeTo(r.pressure[idxAt(1.0)], 0.76746, 0.002),
          "C=0.5 h(t=1) ~ 0.76746 (got " + std::to_string(r.pressure[idxAt(1.0)]) + ")");
    check(closeTo(r.pressure[idxAt(4.0)], -0.72249, 0.002),
          "C=0.5 h(t=4) ~ -0.72249 (got " + std::to_string(r.pressure[idxAt(4.0)]) + ")");
    double maxVolErr = 0.0;
    for (size_t i = 0; i < r.pressure.size(); ++i)
        maxVolErr = std::max(maxVolErr,
                             std::fabs(r.volume_change[i] - 0.5 * r.pressure[i]));
    check(maxVolErr < 1e-12, "V = C*h at all 513 samples (max err " +
                                 std::to_string(maxVolErr) + ")");
    double maxAbsRef = 0.0;
    for (double h : r.pressure) maxAbsRef = std::max(maxAbsRef, std::fabs(h));
    check(closeTo(r.max_pressure_reading, maxAbsRef, 1e-12),
          "max_pressure_reading matches max|h|");
    check(closeTo(r.peak_pressure,
                  *std::max_element(r.pressure.begin(), r.pressure.end()), 1e-12),
          "peak_pressure matches max h");

    FullResult off = simulateOriginal(0.5, 0.0);
    check(closeTo(off.pressure[idxAt(1.0)], 1.0, 0.002), "C=0 h(t=1) == 1");
    check(closeTo(off.pressure[idxAt(4.0)], -1.0, 0.002), "C=0 h(t=4) == -1");
    bool allZeroV = true;
    for (double v : off.volume_change) allZeroV &= (v == 0.0);
    check(allZeroV, "C=0 volume_change all zero");

    FullResult tiny = simulateOriginal(0.5, 1e-6);
    double worst = 0.0;
    for (size_t i = 0; i < off.pressure.size(); ++i)
        worst = std::max(worst, std::fabs(tiny.pressure[i] - off.pressure[i]));
    check(worst <= 0.002, "C=1e-6 vs removed pointwise max diff " +
                              std::to_string(worst) + " <= 0.002");

    for (double tc : {0.25, 0.5, 1.0}) {
        FullResult q = simulateOriginal(tc, 0.0);
        check(closeTo(q.max_pressure_reading, 1.0, 1e-6),
              "tc=" + std::to_string(tc) + " max|h| == 1");
        check(closeTo(q.pressure[idxAt(4.0)], -1.0, 0.002),
              "tc=" + std::to_string(tc) + " h(4) == -1");
    }
}

static void testSegmentedEquivalence() {
    std::cout << "[2] segmented 0.5 close -> hold to 4 vs original\n";
    FullResult ref = simulateOriginal(0.5, 0.5);

    SegmentResult s1 = runFirstSegment(0.5, ramp(64, 0.0));   // 0 -> 0.5, 1->0
    check(closeTo(s1.end_time, 0.5, 1e-15), "seg1 end t=0.5");
    check(s1.series.times.size() == 65, "seg1 has 65 samples (0..0.5)");
    check(closeTo(s1.series.pressure.back(), ref.pressure[64], 1e-12),
          "seg1 endpoint matches reference at t=0.5");

    SegmentResult s2 = runContinuation(s1.state_b64, hold(448));  // 0.5 -> 4
    check(closeTo(s2.end_time, 4.0, 1e-15), "seg2 end t=4");
    check(s2.series.times.size() == 449, "seg2 has 449 samples (0.5..4)");
    check(s2.segment_index == 2, "segment index increments to 2");

    Series merged;
    std::vector<SegmentResult> ss = {s1, s2};
    concatSeries(ss, merged);
    check(merged.times.size() == 513, "merged series 513 points");
    double worstP = 0.0, worstT = 0.0;
    for (size_t i = 0; i < 513; ++i) {
        worstP = std::max(worstP, std::fabs(merged.pressure[i] - ref.pressure[i]));
        worstT = std::max(worstT, std::fabs(merged.times[i] - ref.times[i]));
    }
    check(worstP <= 0.002, "pointwise pressure diff vs original <= 0.002 "
                           "(actual " + std::to_string(worstP) + ")");
    check(worstP == 0.0, "segmented recurrence is bit-identical to reference "
                          "(diff " + std::to_string(worstP) + ")");
    check(worstT == 0.0, "cumulative times identical");
    check(closeTo(merged.pressure[512], -0.72249, 0.002), "merged h(4) benchmark");
}

static void testRemovableAccumulatorScenario() {
    std::cout << "[3] accumulator removed: 0.25 -> q=0.5; 0.5 close/hold; "
                 "fixed; h(2.125)\n";
    for (int variant = 0; variant < 2; ++variant) {
        const char* name = variant == 0 ? "A close fully at 0.5"
                                        : "B hold 0.5 after 0.5";
        SegmentResult r1 = runFirstSegment(0.0, ramp(32, 0.5));  // 0..0.25
        check(closeTo(r1.series.pressure.back(), 0.5, 1e-12),
              std::string(name) + ": h(0.25)=0.5");
        check(closeTo(r1.series.valve_flow.back(), 0.5, 1e-15),
              std::string(name) + ": qv(0.25)=0.5");

        // Continue in a "fresh process": decode the token via runContinuation.
        SegmentResult r2;
        if (variant == 0)
            r2 = runContinuation(r1.state_b64, ramp(32, 0.0));  // 0.25..0.5
        else
            r2 = runContinuation(r1.state_b64, hold(32));        // stay 0.5
        check(closeTo(r2.series.pressure.back(), variant == 0 ? 1.0 : 0.5, 1e-12),
              std::string(name) + ": h(0.5)=" +
                  std::to_string(r2.series.pressure.back()));
        check(closeTo(r2.series.valve_flow.back(), variant == 0 ? 0.0 : 0.5, 1e-15),
              std::string(name) + ": qv(0.5)");

        // Thereafter fixed respective flows until 2.125: 1.625 = 208 units.
        SegmentResult r3 = runContinuation(r2.state_b64, hold(208));
        check(closeTo(r3.end_time, 2.125, 1e-15),
              std::string(name) + ": end t=2.125");
        check(r3.series.times.size() == 209,
              std::string(name) + ": final segment 209 samples");
        double h2125 = r3.series.pressure.back();
        double expected = variant == 0 ? 0.5 : 0.0;
        check(closeTo(h2125, expected, 0.002),
              std::string(name) + ": h(2.125)=" + std::to_string(h2125) +
                  " expected " + std::to_string(expected));

        // Wave before breakpoint returned at original time: build the whole
        // merged curve and inspect the exact 2.125 grid index too.
        Series merged;
        std::vector<SegmentResult> all = {r1, r2, r3};
        concatSeries(all, merged);
        check(merged.times.size() == 273,
              std::string(name) + ": merged 273 points 0..2.125");
        check(closeTo(merged.pressure[idxAt(2.125)], expected, 0.002),
              std::string(name) + ": merged grid h(2.125)");
    }
}

static void testStateLimitsAndTruncation() {
    std::cout << "[4] state size, round-trip, truncation -> errors\n";
    SegmentResult r = runFirstSegment(0.5, ramp(1, 0.0));  // minimal 1/128
    check(r.state_decoded_bytes <= STATE_LIMIT_BYTES,
          "decoded state <= 256 KiB (" + std::to_string(r.state_decoded_bytes) + ")");
    check(r.state_token_length <= STATE_LIMIT_BYTES,
          "base64 token length <= 256 KiB (" + std::to_string(r.state_token_length) + ")");
    bool b64Chars = !r.state_b64.empty() && r.state_b64.size() % 4 == 0;
    for (char ch : r.state_b64) {
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '+' || ch == '/' || ch == '='))
            b64Chars = false;
    }
    check(b64Chars, "state token is canonical base64 text");

    // A full-chain token also stays small.
    SegmentResult a = runFirstSegment(0.0, ramp(32, 0.5));
    SegmentResult b = runContinuation(a.state_b64, ramp(32, 0.0));
    SegmentResult c = runContinuation(b.state_b64, hold(208));
    check(c.state_token_length <= STATE_LIMIT_BYTES, "long-chain token <= 256 KiB");

    auto expectThrow = [](const std::string& token, const std::string& label) {
        bool threw = false;
        try {
            SegmentSpec s = hold(1);
            runContinuation(token, s);
        } catch (const WhError& e) {
            threw = (e.http_status == 400);
        } catch (...) {
            threw = true;
        }
        check(threw, label);
    };
    expectThrow("", "empty state rejected with 4xx");
    expectThrow("not-a-valid-state-token!!!", "garbage state rejected");
    expectThrow(r.state_b64.substr(0, r.state_b64.size() / 2), "half-truncated state rejected");
    expectThrow(r.state_b64.substr(0, r.state_b64.size() - 12), "tail-truncated state rejected");
    std::string corrupted = r.state_b64;
    corrupted[10] = corrupted[10] == 'A' ? 'B' : 'A';
    expectThrow(corrupted, "corrupted state checksum rejected");

    // Repeated continuation from one token must be possible (token is immutable
    // and each call returns a fresh next state).
    SegmentResult c1 = runContinuation(a.state_b64, hold(10));
    SegmentResult c2 = runContinuation(a.state_b64, hold(10));
    check(closeTo(c1.series.pressure.back(), c2.series.pressure.back(), 0.0) &&
              c1.state_b64 == c2.state_b64,
          "same token + same segment => identical repeated continuation");
}

static void testValidation() {
    std::cout << "[5] request validation and cumulative cap\n";
    auto expectWh = [](std::function<void()> fn, int status, const std::string& label) {
        bool ok = false;
        try {
            fn();
        } catch (const WhError& e) {
            ok = (e.http_status == status);
        } catch (...) {
            ok = false;
        }
        check(ok, label);
    };
    expectWh([] { runFirstSegment(2.0, ramp(64, 0.0)); }, 400,
             "compliance > 1 rejected");
    expectWh([] { runFirstSegment(-0.1, ramp(64, 0.0)); }, 400,
             "negative compliance rejected");
    expectWh([] { runFirstSegment(0.5, ramp(0, 0.0)); }, 400,
             "zero-duration segment rejected");
    expectWh([] {
        SegmentSpec s = ramp(64, 0.0);
        durationToUnits(0.1);  // not a 1/128 multiple
        (void)s;
    }, 400, "non-grid duration 0.1 rejected");
    expectWh([] { durationToUnits(16.0 + 1.0 / 128.0); }, 400,
             "cumulative > 16 rejected at duration level");
    // Build a state at t=16 then one more unit must fail.
    SegmentResult big = runFirstSegment(0.0, hold(MAX_CUMULATIVE_UNITS));
    check(closeTo(big.end_time, 16.0, 1e-12), "single segment to t=16 allowed");
    expectWh([&] { runContinuation(big.state_b64, hold(1)); }, 400,
             "continuation past t=16 rejected");
    expectWh([] { runFirstSegment(0.0, ramp(32, -0.2)); }, 400,
             "negative target flow rejected");

    // Boundary grid values accepted.
    check(durationToUnits(1.0 / 128.0) == 1, "duration 1/128 => 1 unit");
    check(durationToUnits(2.125) == 272, "duration 2.125 => 272 units");
}

static void testCAbi() {
    std::cout << "[6] C ABI (bench link surface)\n";
    int status = 0;
    char* out = wh_full_json(
        "{\"closure_time\":0.5,\"compliance\":0.5}", &status);
    check(out != nullptr && status == 200, "wh_full_json status 200");
    std::string body(out ? out : "");
    wh_free(out);
    check(body.find("\"sample_count\":513") != std::string::npos ||
              body.find("\"sample_count\": 513") != std::string::npos,
          "wh_full_json returns sample_count 513");
    check(body.find("0.767") != std::string::npos, "wh_full_json carries benchmark pressure");

    char* seg = wh_segment_json(
        "{\"compliance\":0,\"duration\":0.25,\"target_flow\":0.5}", &status);
    check(seg != nullptr && status == 200, "wh_segment_json first call 200");
    std::string sbody(seg ? seg : "");
    wh_free(seg);
    check(sbody.find("\"state\"") != std::string::npos &&
              sbody.find("\"times\"") != std::string::npos &&
              sbody.find("\"pressure\"") != std::string::npos,
          "wh_segment_json returns times/pressure/state");

    char* bad = wh_segment_json("{\"duration\":0.25}", &status);
    check(bad != nullptr && status == 400, "wh_segment_json missing compliance/state -> 400");
    std::string bbody(bad ? bad : "");
    wh_free(bad);
    check(bbody.find("error") != std::string::npos, "C ABI error JSON has error field");
    check(std::string(wh_version()).find("water-hammer") != std::string::npos,
          "wh_version reports solver name");
}

int main() {
    std::cout << "water-hammer C++ core tests (" << wh::versionString() << ")\n";
    testOriginalContract();
    testSegmentedEquivalence();
    testRemovableAccumulatorScenario();
    testStateLimitsAndTruncation();
    testValidation();
    testCAbi();
    std::cout << "\n" << g_checks << " checks, " << g_failures << " failures\n";
    if (g_failures != 0) {
        std::cout << "TESTS FAILED\n";
        return 1;
    }
    std::cout << "ALL TESTS PASSED\n";
    return 0;
}
