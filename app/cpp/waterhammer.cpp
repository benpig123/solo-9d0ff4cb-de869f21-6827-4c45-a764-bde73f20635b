// Implementation of the water-hammer core and its checkpointable segment API.
#include "waterhammer.h"

#include <cctype>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <utility>
#include <array>

namespace wh {

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

static std::string errorJson(const std::string& message) {
    whjson::Value o;
    o.type = whjson::Type::Object;
    o.object["error"] = whjson::Value(message);
    return o.dump();
}

static const whjson::Value* pickField(const whjson::Value& req,
                                      std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        const whjson::Value* v = req.find(k);
        if (v != nullptr) return v;
    }
    return nullptr;
}

static bool numberField(const whjson::Value& req,
                        std::initializer_list<const char*> keys, double& out) {
    const whjson::Value* v = pickField(req, keys);
    if (v == nullptr) return false;
    return v->asNumber(out);
}

static whjson::Value doubleArray(const std::vector<double>& v) {
    whjson::Value a;
    a.type = whjson::Type::Array;
    a.array.reserve(v.size());
    for (double x : v) a.array.emplace_back(x);
    return a;
}

double validateCompliance(double c) {
    if (!std::isfinite(c)) throw WhError("'compliance' must be a finite number");
    if (c == 0.0) return 0.0;  // explicit "accumulator removed"
    if (c < COMPLIANCE_MIN || c > COMPLIANCE_MAX)
        throw WhError("'compliance' must be 0 (removed) or within [1e-6, 1]");
    return c;
}

int validateUnits(int units) {
    if (units < 1)
        throw WhError("segment duration must be a positive integer multiple of 1/128");
    if ((uint64_t)units * INTERNAL_PER_OUTPUT > MAX_CUMULATIVE_STEPS)
        throw WhError("cumulative segment duration may not exceed 16 time units");
    return units;
}

int durationToUnits(double seconds) {
    if (!std::isfinite(seconds) || seconds <= 0.0)
        throw WhError("'duration' must be a positive number of seconds");
    long long u = std::llround(seconds * 128.0);
    if (u < 1)
        throw WhError("segment duration must be a positive integer multiple of 1/128");
    double grid = (double)u * OUTPUT_DT;
    if (std::fabs(seconds - grid) > 1e-9)
        throw WhError("segment duration must be an integer multiple of 1/128 "
                      "(e.g. 0.25, 0.5, 1.625)");
    return validateUnits((int)u);
}

// Original valve law: linear 1 -> 0 over [0, tc], zero afterwards.
static double valveFlowOriginal(double t, double tc) {
    if (t <= 0.0) return 1.0;
    if (t >= tc) return 0.0;
    return 1.0 - t / tc;
}

// ---------------------------------------------------------------------------
// Checkpoint binary codec (fixed 64-byte little-endian header + 16384 doubles)
// ---------------------------------------------------------------------------

static constexpr uint8_t STATE_MAGIC[4] = {'W', 'H', 'S', 0x01};
static constexpr uint16_t STATE_VERSION = 1;
static constexpr uint16_t STATE_HEADER_LEN = 64;
static constexpr size_t STATE_RING_BYTES =
    (size_t)ROUND_TRIP_STEPS * sizeof(double);
static constexpr size_t STATE_BLOB_BYTES = STATE_HEADER_LEN + STATE_RING_BYTES;

static void putU16(std::vector<uint8_t>& b, size_t off, uint16_t v) {
    b[off] = (uint8_t)(v & 0xff);
    b[off + 1] = (uint8_t)((v >> 8) & 0xff);
}
static void putU32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    for (int i = 0; i < 4; ++i) b[off + i] = (uint8_t)((v >> (8 * i)) & 0xff);
}
static void putU64(std::vector<uint8_t>& b, size_t off, uint64_t v) {
    for (int i = 0; i < 8; ++i) b[off + i] = (uint8_t)((v >> (8 * i)) & 0xff);
}
static void putF64(std::vector<uint8_t>& b, size_t off, double x) {
    uint64_t bits;
    std::memcpy(&bits, &x, sizeof(bits));
    putU64(b, off, bits);
}
static uint16_t getU16(const uint8_t* p, size_t off) {
    return (uint16_t)(p[off] | (p[off + 1] << 8));
}
static uint32_t getU32(const uint8_t* p, size_t off) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= (uint32_t)p[off + i] << (8 * i);
    return v;
}
static uint64_t getU64(const uint8_t* p, size_t off) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= (uint64_t)p[off + i] << (8 * i);
    return v;
}
static double getF64(const uint8_t* p, size_t off) {
    uint64_t bits = getU64(p, off);
    double x;
    std::memcpy(&x, &bits, sizeof(x));
    return x;
}

static uint32_t crc32Ieee(const uint8_t* data, size_t n) {
    // Function-local static initialisation is thread-safe (C++11 magic statics),
    // so concurrent segment requests may all compute checksums.
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i)
        crc = table[(crc ^ data[i]) & 0xffu] ^ (crc >> 8);
    return crc ^ 0xffffffffu;
}

static const char B64_ALPHABET[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static std::string base64Encode(const uint8_t* data, size_t n) {
    std::string out;
    out.reserve(((n + 2) / 3) * 4);
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < n) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < n) v |= (uint32_t)data[i + 2];
        out.push_back(B64_ALPHABET[(v >> 18) & 63]);
        out.push_back(B64_ALPHABET[(v >> 12) & 63]);
        out.push_back(i + 1 < n ? B64_ALPHABET[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < n ? B64_ALPHABET[v & 63] : '=');
    }
    return out;
}

// Strict decoder: standard or URL-safe alphabet, optional whitespace, correct
// padding.  Returns false on any malformed token.
static bool base64Decode(const std::string& s, std::vector<uint8_t>& out) {
    int map[256];
    for (int i = 0; i < 256; ++i) map[i] = -1;
    for (int i = 0; i < 64; ++i) map[(unsigned char)B64_ALPHABET[i]] = i;
    map[(unsigned char)'-'] = 62;  // url-safe
    map[(unsigned char)'_'] = 63;
    map[(unsigned char)'='] = -2;  // padding marker

    std::vector<uint8_t> bytes;
    int quad[4];
    int qn = 0;
    bool padSeen = false;
    for (char ch : s) {
        unsigned char c = (unsigned char)ch;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        int m = map[c];
        if (m == -1) return false;  // illegal character
        if (m == -2) {              // '='
            if (qn < 2) return false;
            padSeen = true;
            while (qn < 4) quad[qn++] = 0;
            break;
        }
        if (padSeen) return false;  // data after padding
        quad[qn++] = m;
        if (qn == 4) {
            bytes.push_back((uint8_t)((quad[0] << 2) | (quad[1] >> 4)));
            bytes.push_back((uint8_t)(((quad[1] & 0x0f) << 4) | (quad[2] >> 2)));
            bytes.push_back((uint8_t)(((quad[2] & 0x03) << 6) | quad[3]));
            qn = 0;
        }
    }
    if (qn != 0) {
        // A final partial group without padding is still accepted for tokens
        // produced by encoders that omit padding; but our encoder always
        // pads, so a short group means truncation.
        if (qn == 2) {
            bytes.push_back((uint8_t)((quad[0] << 2) | (quad[1] >> 4)));
        } else if (qn == 3) {
            bytes.push_back((uint8_t)((quad[0] << 2) | (quad[1] >> 4)));
            bytes.push_back((uint8_t)(((quad[1] & 0x0f) << 4) | (quad[2] >> 2)));
        } else {
            return false;
        }
    }
    out = std::move(bytes);
    return true;
}

struct StateBlob {
    double compliance = 0.0;
    uint64_t k = 0;                 // internal steps already computed
    double h = 0.0;                 // h at step k
    double q = 1.0;                 // valve flow at step k (segment start qv)
    uint32_t seg_index = 0;         // number of segments already applied
    std::vector<double> ring;       // g[k] delay line, length ROUND_TRIP_STEPS
};

static std::string encodeState(const StateBlob& st) {
    if (st.ring.size() != (size_t)ROUND_TRIP_STEPS)
        throw WhError("internal state error: bad ring size", 500);
    std::vector<uint8_t> blob(STATE_BLOB_BYTES, 0);
    std::memcpy(blob.data(), STATE_MAGIC, 4);
    putU16(blob, 4, STATE_VERSION);
    putU16(blob, 6, STATE_HEADER_LEN);
    putU32(blob, 8, st.seg_index);
    putU32(blob, 12, 0);  // flags
    putU64(blob, 16, st.k);
    putF64(blob, 24, st.compliance);
    putF64(blob, 32, st.h);
    putF64(blob, 40, st.q);
    putU32(blob, 48, (uint32_t)ROUND_TRIP_STEPS);
    putU32(blob, 52, (uint32_t)STATE_BLOB_BYTES);
    putU32(blob, 56, 0);  // crc placeholder
    putU32(blob, 60, 0);  // reserved
    for (int i = 0; i < ROUND_TRIP_STEPS; ++i)
        putF64(blob, STATE_HEADER_LEN + (size_t)i * 8, st.ring[i]);
    uint32_t crc = crc32Ieee(blob.data(), blob.size());
    putU32(blob, 56, crc);
    if (blob.size() > STATE_LIMIT_BYTES)
        throw WhError("serialized state exceeds the 256 KiB limit", 500);
    return base64Encode(blob.data(), blob.size());
}

static StateBlob decodeState(const std::string& token) {
    if (token.empty())
        throw WhError("empty segment state: pass the 'state' token returned by "
                      "the previous segment (or omit it for the first segment)");
    std::vector<uint8_t> raw;
    if (!base64Decode(token, raw) || raw.empty())
        throw WhError("invalid or truncated segment state: token is not valid base64");
    if (raw.size() < STATE_HEADER_LEN)
        throw WhError("truncated segment state: header is incomplete");
    if (std::memcmp(raw.data(), STATE_MAGIC, 4) != 0)
        throw WhError("invalid segment state: bad magic");
    uint16_t version = getU16(raw.data(), 4);
    uint16_t headerLen = getU16(raw.data(), 6);
    if (version != STATE_VERSION || headerLen != STATE_HEADER_LEN)
        throw WhError("unsupported segment state version");
    uint32_t ringLen = getU32(raw.data(), 48);
    uint32_t total = getU32(raw.data(), 52);
    uint32_t crc = getU32(raw.data(), 56);
    if (ringLen != (uint32_t)ROUND_TRIP_STEPS || total != (uint32_t)raw.size() ||
        raw.size() != STATE_BLOB_BYTES)
        throw WhError("truncated or malformed segment state: length mismatch");
    if (raw.size() > STATE_LIMIT_BYTES)
        throw WhError("segment state exceeds the 256 KiB limit");

    std::vector<uint8_t> checked = raw;
    putU32(checked, 56, 0);  // crc field zeroed for the checksum
    if (crc32Ieee(checked.data(), checked.size()) != crc)
        throw WhError("segment state checksum mismatch: the token is truncated or corrupted");

    StateBlob st;
    st.seg_index = getU32(raw.data(), 8);
    st.k = getU64(raw.data(), 16);
    st.compliance = getF64(raw.data(), 24);
    st.h = getF64(raw.data(), 32);
    st.q = getF64(raw.data(), 40);
    if (!std::isfinite(st.compliance) || !std::isfinite(st.h) || !std::isfinite(st.q))
        throw WhError("malformed segment state: non-finite values");
    if (!(st.compliance == 0.0 ||
          (st.compliance >= COMPLIANCE_MIN && st.compliance <= COMPLIANCE_MAX)))
        throw WhError("segment state carries an out-of-range compliance");
    if (st.k > MAX_CUMULATIVE_STEPS)
        throw WhError("segment state is beyond the cumulative 16-time-unit limit");
    if (st.seg_index > 1000000u)
        throw WhError("malformed segment state: bad segment counter");
    st.ring.resize(ROUND_TRIP_STEPS);
    for (int i = 0; i < ROUND_TRIP_STEPS; ++i) {
        st.ring[i] = getF64(raw.data(), STATE_HEADER_LEN + (size_t)i * 8);
        if (!std::isfinite(st.ring[i]))
            throw WhError("malformed segment state: non-finite history");
    }
    return st;
}

// ---------------------------------------------------------------------------
// Time-stepping engine.  Equivalent recurrence to the reference solver but
// with the two history arrays collapsed into the single delayed invariant
// g[k] = 2 h[k] - jp[k] (see prototype proof / README).
// ---------------------------------------------------------------------------

class Engine {
public:
    double C;
    uint64_t k = 0;          // steps completed
    double h = 0.0;          // current valve pressure
    double q = 1.0;          // current valve flow
    std::vector<double> ring;  // slot k % ROUND_TRIP_STEPS holds g[k]

    explicit Engine(double compliance)
        : C(compliance), ring(ROUND_TRIP_STEPS, 0.0) {}

    void restore(const StateBlob& st) {
        C = st.compliance;
        k = st.k;
        h = st.h;
        q = st.q;
        ring = st.ring;
    }

    // Advance one internal step to time (k+1)*INTERNAL_DT with the valve flow
    // sampled at the new time (matches the reference's backward-Euler update).
    void step(double qvNew) {
        uint64_t kk = k + 1;
        double jp = 0.0;  // no reflected wave before the 2 s round trip
        if (kk >= (uint64_t)ROUND_TRIP_STEPS)
            jp = -ring[(size_t)(kk % (uint64_t)ROUND_TRIP_STEPS)];  // g[k-LAG]
        double rhs = jp - (qvNew - 1.0);
        double hNew;
        if (C > 0.0)
            hNew = (C * h + INTERNAL_DT * rhs) / (C + INTERNAL_DT);  // backward Euler
        else
            hNew = rhs;  // C == 0: exact algebraic boundary
        double g = 2.0 * hNew - jp;
        ring[(size_t)(kk % (uint64_t)ROUND_TRIP_STEPS)] = g;
        k = kk;
        h = hNew;
        q = qvNew;
    }
};

static void appendSample(const Engine& e, Series& s) {
    s.times.push_back((double)e.k * INTERNAL_DT);
    s.pressure.push_back(e.h);
    s.volume_change.push_back(e.C * e.h);
    s.valve_flow.push_back(e.q);
}

static SegmentResult runSegmentBlob(StateBlob st, const SegmentSpec& spec) {
    validateUnits(spec.units);
    uint64_t addSteps = (uint64_t)spec.units * INTERNAL_PER_OUTPUT;
    if (st.k + addSteps > MAX_CUMULATIVE_STEPS)
        throw WhError("cumulative duration would exceed 16 (segment boundaries "
                      "are multiples of 1/128 from t=0)");
    if (!spec.hold && (!spec.has_target || !std::isfinite(spec.target_flow) ||
                       spec.target_flow < 0.0))
        throw WhError("segment requires either a non-negative 'target_flow' "
                      "or hold mode ('hold': true / \"mode\":\"hold\")");

    Engine e(st.compliance);
    e.restore(st);

    SegmentResult res;
    res.segment_index = (int)st.seg_index + 1;
    res.compliance = st.compliance;
    res.accumulator_installed = st.compliance > 0.0;
    res.start_time = (double)st.k * INTERNAL_DT;
    res.duration = (double)spec.units * OUTPUT_DT;
    res.end_time = res.start_time + res.duration;
    res.flow_start = e.q;
    double qEnd = spec.hold ? e.q : spec.target_flow;
    res.flow_end = qEnd;
    res.flow_held = spec.hold;

    // Segment-head sample (t = start time, inclusive).
    appendSample(e, res.series);

    uint64_t nSteps = addSteps;
    double qStart = e.q;
    for (uint64_t i = 1; i <= nSteps; ++i) {
        double qv;
        if (spec.hold) {
            qv = qStart;
        } else if (i == nSteps) {
            qv = qEnd;  // exact endpoint
        } else {
            double frac = (double)i / (double)nSteps;
            qv = qStart + (qEnd - qStart) * frac;
        }
        e.step(qv);
        if (i % INTERNAL_PER_OUTPUT == 0)
            appendSample(e, res.series);
    }

    StateBlob out;
    out.compliance = e.C;
    out.k = e.k;
    out.h = e.h;
    out.q = e.q;
    out.seg_index = st.seg_index + 1;
    out.ring = std::move(e.ring);
    res.state_b64 = encodeState(out);
    res.state_decoded_bytes = STATE_BLOB_BYTES;
    res.state_token_length = res.state_b64.size();
    return res;
}

SegmentResult runFirstSegment(double compliance, const SegmentSpec& spec) {
    validateCompliance(compliance);
    StateBlob initial;
    initial.compliance = compliance;
    initial.k = 0;
    initial.h = 0.0;
    initial.q = 1.0;
    initial.seg_index = 0;
    initial.ring.assign(ROUND_TRIP_STEPS, 0.0);  // g[0] == 0 and unused slots
    return runSegmentBlob(std::move(initial), spec);
}

SegmentResult runContinuation(const std::string& state_b64,
                              const SegmentSpec& spec) {
    StateBlob st = decodeState(state_b64);
    return runSegmentBlob(std::move(st), spec);
}

// ---------------------------------------------------------------------------
// Original /water-hammer full-window simulation (compatibility contract)
// ---------------------------------------------------------------------------

FullResult simulateOriginal(double closure_time, double compliance) {
    if (!std::isfinite(closure_time) || closure_time < CLOSURE_MIN ||
        closure_time > CLOSURE_MAX)
        throw WhError("'closure_time' must be within [0.25, 1]");
    validateCompliance(compliance);

    int nSteps = (int)std::llround(FULL_WINDOW_END / INTERNAL_DT);
    Engine e(compliance);

    FullResult r;
    r.times.reserve(OUTPUT_SAMPLES_FULL);
    r.pressure.reserve(OUTPUT_SAMPLES_FULL);
    r.volume_change.reserve(OUTPUT_SAMPLES_FULL);
    r.times.push_back(0.0);
    r.pressure.push_back(0.0);
    r.volume_change.push_back(0.0);

    for (int k = 1; k <= nSteps; ++k) {
        double t = (double)k * INTERNAL_DT;
        e.step(valveFlowOriginal(t, closure_time));
        if (k % INTERNAL_PER_OUTPUT == 0) {
            r.times.push_back(t);
            r.pressure.push_back(e.h);
            r.volume_change.push_back(compliance * e.h);
        }
    }
    double maxAbs = 0.0;
    double peak = -std::numeric_limits<double>::infinity();
    for (double h : r.pressure) {
        maxAbs = std::max(maxAbs, std::fabs(h));
        peak = std::max(peak, h);
    }
    r.max_pressure_reading = maxAbs;
    r.peak_pressure = peak;
    return r;
}

// ---------------------------------------------------------------------------
// JSON request -> spec extraction
// ---------------------------------------------------------------------------

static SegmentSpec extractSegmentSpec(const whjson::Value& req) {
    SegmentSpec spec;

    // Duration: integer unit count takes precedence when explicitly given.
    double unitsD = 0.0;
    bool haveUnits = numberField(
        req, {"duration_units", "durationUnits", "units", "unit_count",
              "step_units", "duration_steps", "steps", "ticks", "n"},
        unitsD);
    if (haveUnits) {
        if (unitsD < 1.0 || std::floor(unitsD) != unitsD)
            throw WhError("duration unit count must be a positive integer "
                          "(units of 1/128)");
        spec.units = (int)unitsD;
        validateUnits(spec.units);
    } else {
        double seconds = 0.0;
        if (!numberField(req,
                         {"duration", "duration_seconds", "duration_sec",
                          "segment_duration", "duration_time", "length",
                          "closure_time"},
                         seconds))
            throw WhError("segment requires 'duration': a positive number of "
                          "seconds that is an integer multiple of 1/128 "
                          "(cumulative <= 16)");
        spec.units = durationToUnits(seconds);
    }

    // Flow policy.
    bool explicitHold = false;
    const whjson::Value* holdFlag = pickField(
        req, {"hold", "hold_flow", "hold_current", "keep_flow",
              "constant_flow", "flow_hold"});
    if (holdFlag != nullptr) {
        if (holdFlag->isBool()) {
            explicitHold = holdFlag->boolean;
        } else {
            bool b = false;
            if (holdFlag->asBool(b)) explicitHold = b;
            else if (holdFlag->isString()) {
                std::string m = holdFlag->string;
                for (char& ch : m) ch = (char)std::tolower((unsigned char)ch);
                explicitHold = (m == "hold" || m == "keep" || m == "constant" ||
                                m == "same" || m == "true" || m == "1");
            }
        }
    }
    const whjson::Value* mode = pickField(
        req, {"mode", "flow_mode", "flowMode", "flow_policy", "flowPolicy",
              "policy", "flow_type", "flowType"});
    if (mode != nullptr && mode->isString()) {
        std::string m = mode->string;
        for (char& ch : m) ch = (char)std::tolower((unsigned char)ch);
        if (m.find("hold") != std::string::npos || m == "keep" ||
            m == "constant" || m == "same")
            explicitHold = true;
        else if (m.find("ramp") != std::string::npos ||
                 m.find("linear") != std::string::npos ||
                 m.find("target") != std::string::npos)
            explicitHold = false;
    }

    double target = 0.0;
    bool haveTarget = numberField(
        req,
        {"target_flow", "targetFlow", "flow_target", "flowTarget", "target",
         "end_flow", "flow_end", "flowEnd", "final_flow", "flow_final",
         "qv_end", "valve_flow_end", "q_end", "flow", "qv", "q"},
        target);
    if (haveTarget) {
        if (!std::isfinite(target) || target < 0.0)
            throw WhError("'target_flow' must be a finite non-negative number");
        spec.target_flow = target;
        spec.has_target = true;
    }
    spec.hold = explicitHold || !haveTarget;
    if (spec.hold) spec.has_target = false;  // hold wins / default policy
    return spec;
}

static std::string segmentStateToken(const whjson::Value& req) {
    const whjson::Value* sv = pickField(
        req, {"state", "state_token", "stateToken", "checkpoint",
              "segment_state", "segmentState", "next_state", "nextState",
              "state_b64"});
    if (sv == nullptr) return std::string();
    if (!sv->isString())
        throw WhError("'state' must be the base64 token returned by the previous segment");
    return sv->string;
}

// ---------------------------------------------------------------------------
// Response builders
// ---------------------------------------------------------------------------

std::string buildFullResponse(const whjson::Value& req, int& http_status) {
    http_status = 200;
    double tc = 0.0, c = 0.0;
    if (!numberField(req, {"closure_time", "closureTime", "closure_duration", "tc"}, tc))
        throw WhError("parameters 'closure_time' and 'compliance' are required");
    if (!numberField(req, {"compliance", "compliance_value", "c", "C",
                           "accumulator_compliance"}, c))
        throw WhError("parameters 'closure_time' and 'compliance' are required");

    FullResult r = simulateOriginal(tc, c);

    whjson::Value o;
    o.type = whjson::Type::Object;
    o.object["closure_time"] = whjson::Value(tc);
    o.object["compliance"] = whjson::Value(c);
    o.object["accumulator_installed"] = whjson::Value(c > 0.0);
    whjson::Value win;
    win.type = whjson::Type::Array;
    win.array.emplace_back(0.0);
    win.array.emplace_back(FULL_WINDOW_END);
    o.object["time_window"] = std::move(win);
    o.object["time_step"] = whjson::Value(OUTPUT_DT);
    o.object["sample_count"] = whjson::Value::integer((int64_t)r.times.size());
    o.object["times"] = doubleArray(r.times);
    o.object["pressure"] = doubleArray(r.pressure);
    o.object["volume_change"] = doubleArray(r.volume_change);
    o.object["max_pressure_reading"] = whjson::Value(r.max_pressure_reading);
    o.object["peak_pressure"] = whjson::Value(r.peak_pressure);
    return o.dump();
}

std::string buildSegmentResponse(const whjson::Value& req, int& http_status) {
    http_status = 200;
    SegmentSpec spec = extractSegmentSpec(req);

    std::string token = segmentStateToken(req);
    SegmentResult r;
    if (!token.empty()) {
        r = runContinuation(token, spec);
    } else {
        double c = 0.0;
        if (!numberField(req, {"compliance", "compliance_value", "c", "C",
                               "accumulator_compliance"}, c))
            throw WhError("first segment requires 'compliance' (original range: "
                          "0 or [1e-6, 1]); continuation requires the previous "
                          "segment's 'state' token");
        r = runFirstSegment(c, spec);
    }

    whjson::Value o;
    o.type = whjson::Type::Object;
    o.object["ok"] = whjson::Value(true);
    o.object["endpoint"] = whjson::Value("/water-hammer/segment");
    o.object["segment_index"] = whjson::Value::integer((int64_t)r.segment_index);
    o.object["compliance"] = whjson::Value(r.compliance);
    o.object["accumulator_installed"] = whjson::Value(r.accumulator_installed);
    o.object["start_time"] = whjson::Value(r.start_time);
    o.object["end_time"] = whjson::Value(r.end_time);
    o.object["duration"] = whjson::Value(r.duration);
    o.object["time_step"] = whjson::Value(OUTPUT_DT);
    o.object["grid_unit_seconds"] = whjson::Value(OUTPUT_DT);
    o.object["sample_count"] = whjson::Value::integer((int64_t)r.series.times.size());
    o.object["times"] = doubleArray(r.series.times);
    o.object["pressure"] = doubleArray(r.series.pressure);
    o.object["volume_change"] = doubleArray(r.series.volume_change);
    o.object["valve_flow"] = doubleArray(r.series.valve_flow);
    o.object["flow_start"] = whjson::Value(r.flow_start);
    o.object["flow_end"] = whjson::Value(r.flow_end);
    o.object["flow_policy"] =
        whjson::Value(r.flow_held ? "hold" : "ramp");
    o.object["end_pressure"] = whjson::Value(r.series.pressure.back());
    o.object["final_pressure"] = whjson::Value(r.series.pressure.back());

    // The opaque checkpoint, under the common key names a bench may use.
    whjson::Value stateVal(r.state_b64);
    o.object["state"] = stateVal;
    o.object["state_token"] = whjson::Value(r.state_b64);
    o.object["checkpoint"] = whjson::Value(r.state_b64);
    o.object["next_state"] = whjson::Value(r.state_b64);
    o.object["state_format"] = whjson::Value("wh-state-v1-base64");
    o.object["state_decoded_bytes"] =
        whjson::Value::integer((int64_t)r.state_decoded_bytes);
    o.object["state_token_length"] =
        whjson::Value::integer((int64_t)r.state_token_length);
    o.object["state_limit_bytes"] =
        whjson::Value::integer((int64_t)STATE_LIMIT_BYTES);
    return o.dump();
}

std::string handleFullJson(const std::string& request_json, int& http_status) {
    std::string parseError;
    whjson::Value req = whjson::Value::parse(
        request_json.empty() ? "{}" : request_json, &parseError);
    if (!parseError.empty())
        throw WhError("request body must be a JSON object (" + parseError + ")");
    if (!req.isObject())
        throw WhError("request body must be a JSON object");
    return buildFullResponse(req, http_status);
}

std::string handleSegmentJson(const std::string& request_json, int& http_status) {
    std::string parseError;
    whjson::Value req = whjson::Value::parse(
        request_json.empty() ? "{}" : request_json, &parseError);
    if (!parseError.empty())
        throw WhError("request body must be a JSON object (" + parseError + ")");
    if (!req.isObject())
        throw WhError("request body must be a JSON object");
    return buildSegmentResponse(req, http_status);
}

const char* versionString() { return "water-hammer-cpp/1.0.0"; }

}  // namespace wh

// ---------------------------------------------------------------------------
// C ABI for bench linking
// ---------------------------------------------------------------------------

extern "C" char* wh_full_json(const char* request_json, int* http_status) {
    int status = 200;
    std::string body;
    try {
        body = wh::handleFullJson(request_json ? request_json : "{}", status);
    } catch (const wh::WhError& e) {
        status = e.http_status;
        body = wh::errorJson(e.message);
    } catch (const std::exception& e) {
        status = 400;
        body = wh::errorJson(std::string("request failed: ") + e.what());
    }
    if (http_status) *http_status = status;
    char* out = (char*)std::malloc(body.size() + 1);
    if (!out) return nullptr;
    std::memcpy(out, body.c_str(), body.size() + 1);
    return out;
}

extern "C" char* wh_segment_json(const char* request_json, int* http_status) {
    int status = 200;
    std::string body;
    try {
        body = wh::handleSegmentJson(request_json ? request_json : "{}", status);
    } catch (const wh::WhError& e) {
        status = e.http_status;
        body = wh::errorJson(e.message);
    } catch (const std::exception& e) {
        status = 400;
        body = wh::errorJson(std::string("request failed: ") + e.what());
    }
    if (http_status) *http_status = status;
    char* out = (char*)std::malloc(body.size() + 1);
    if (!out) return nullptr;
    std::memcpy(out, body.c_str(), body.size() + 1);
    return out;
}

extern "C" void wh_free(void* pointer) { std::free(pointer); }

extern "C" const char* wh_version(void) { return wh::versionString(); }
